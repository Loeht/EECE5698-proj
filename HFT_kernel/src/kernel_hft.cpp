#include "ap_axi_sdata.h"
#include "ap_int.h"
#include "hls_stream.h"
#include "hls_vector.h"
#include "mqttsn_tick.h"
#include "hft_order.h"
#include "alma_weights.h"
#include "strategy_params.h"

#define DATA_WIDTH 512
#define DEST_WIDTH 16
#define MAX_STREAMS 256
#define MAX_BEATS 2 // longest quote we accept is 128 bytes

typedef ap_uint<21> price_t;
typedef ap_uint<21> volume_t;

typedef ap_axiu<DATA_WIDTH, 1, 1, DEST_WIDTH> axis_packet;

// per stream state
static price_t book_bid_price[MAX_STREAMS];
static price_t book_ask_price[MAX_STREAMS];
static volume_t book_bid_volume[MAX_STREAMS];
static volume_t book_ask_volume[MAX_STREAMS];
static int have_bid[MAX_STREAMS];
static int have_ask[MAX_STREAMS];
typedef ap_uint<39> alma_term_t;
typedef hls::vector<alma_term_t, ALMA_WINDOW> alma_vector_t;
static alma_vector_t mid_history[MAX_STREAMS];
static int history_filled[MAX_STREAMS];
static int position[MAX_STREAMS];
static int cooldown_left[MAX_STREAMS];
static unsigned int stream_run_id[MAX_STREAMS];
static unsigned int next_order_id = 1;

static alma_vector_t vector_shift_in(const alma_vector_t &history, alma_term_t newest)
{
    alma_vector_t shifted;
    for (int j = 0; j < ALMA_WINDOW - 1; j++)
    {
#pragma HLS UNROLL
        shifted[j] = history[j + 1];
    }
    shifted[ALMA_WINDOW - 1] = newest;
    return shifted;
}

struct quote
{
    int stream;
    int message_id;
    unsigned long long timestamp_ns;
    int has_bid;
    int has_ask;
    price_t bid_price;
    volume_t bid_volume;
    price_t ask_price;
    volume_t ask_volume;
};

typedef ap_uint<1024> message_t;

static unsigned char byte_at(const message_t &message, int index)
{
    if (index < 0 || index >= 128)
        return 0;
    return message.range(8 * index + 7, 8 * index);
}

enum parse_state
{
    EXPECT_TAG,
    EXPECT_LENGTH,
    READ_DIGITS
};

// price and size of an ask or bid while it is being parsed
struct side_fields
{
    price_t price;
    volume_t volume;
    bool has_price;
    bool has_volume;
};

static void store_side(quote &q, int which, const side_fields &side)
{
    if (which == QUOTE_FIELD_ASK)
    {
        q.ask_price = side.price;
        q.ask_volume = side.volume;
        q.has_ask = 1;
    }
    else
    {
        q.bid_price = side.price;
        q.bid_volume = side.volume;
        q.has_bid = 1;
    }
}

// Decodes the protobuf Quote inside an MQTT-SN PUBLISH, one byte per loop iteration.
// Fields are [tag][length][ascii digits]; the ask and bid are nested messages holding price and size.
static bool parse_quote(const message_t &message, quote &q)
{
    int length = byte_at(message, 0);
    if (length < MQTTSN_HDR_LEN || length > MQTTSN_MAX_LEN || byte_at(message, 1) != MQTTSN_PUBLISH)
        return false;
    int topic = (byte_at(message, 3) << 8) | byte_at(message, 4);
    if (topic == 0 || topic > MAX_STREAMS)
        return false;
    q = quote();
    q.stream = topic - 1;
    q.message_id = (byte_at(message, 5) << 8) | byte_at(message, 6);

    parse_state state = EXPECT_TAG;
    bool malformed = false;
    int field = 0; // field number from the last tag
    int data_left = 0; // digits left in the current field
    int side_left = 0; // bytes left in the ask / bid we are inside, 0 = not inside one
    int side_which = 0; // QUOTE_FIELD_ASK or QUOTE_FIELD_BID
    side_fields side = {};
    unsigned long long value = 0;

    for (int i = MQTTSN_HDR_LEN; i < MQTTSN_MAX_LEN; i++)
    {
        if (i >= length)
            break;
        int byte = byte_at(message, i);
        bool in_side = side_left != 0;
        if (in_side)
            side_left--;
        int room = in_side ? side_left : length - i - 1; // bytes left after this one
        bool field_done = false;

        switch (state)
        {
        case EXPECT_TAG:
            malformed |= (byte & 7) != PB_WIRE_LENGTH_DELIMITED;
            field = byte >> 3;
            state = EXPECT_LENGTH;
            break;

        case EXPECT_LENGTH:
            malformed |= (byte & 0x80) || byte > room;
            value = 0;
            if (!in_side && (field == QUOTE_FIELD_ASK || field == QUOTE_FIELD_BID))
            {
                side_which = field; // step into the ask / bid
                side_left = byte;
                side = {};
                state = EXPECT_TAG;
            }
            else if (byte == 0)
            {
                field_done = true;
                state = EXPECT_TAG;
            }
            else
            {
                data_left = byte;
                state = READ_DIGITS;
            }
            break;

        case READ_DIGITS:
            if (byte >= '0' && byte <= '9') // skips the '.', so "429.26" -> 42926 cents
                value = value * 10 + (byte - '0');
            data_left--;
            if (data_left == 0)
            {
                field_done = true;
                state = EXPECT_TAG;
            }
            break;
        }

        if (field_done)
        {
            if (!in_side && field == QUOTE_FIELD_TIMESTAMP)
                q.timestamp_ns = value;
            if (in_side && field == SIDE_FIELD_PRICE)
            {
                side.price = value;
                side.has_price = true;
            }
            if (in_side && field == SIDE_FIELD_SIZE)
            {
                side.volume = value;
                side.has_volume = true;
            }
        }

        if (in_side && side_left == 0) // reached the end of the ask / bid
        {
            malformed |= state != EXPECT_TAG;
            if (side.has_price && side.has_volume)
                store_side(q, side_which, side);
        }
    }
    return !malformed && state == EXPECT_TAG && side_left == 0 && (q.has_bid || q.has_ask);
}

static bool strategy(const quote &q, unsigned int run_id, hft_order &order)
{
    int stream = q.stream;

    // new run from the host, start the stream from scratch
    if (stream_run_id[stream] != run_id)
    {
        book_bid_price[stream] = 0;
        book_bid_volume[stream] = 0;
        book_ask_price[stream] = 0;
        book_ask_volume[stream] = 0;
        have_bid[stream] = 0;
        have_ask[stream] = 0;
        history_filled[stream] = 0;
        position[stream] = 0;
        cooldown_left[stream] = 0;
        stream_run_id[stream] = run_id;
    }

    if (q.has_bid)
    {
        book_bid_price[stream] = q.bid_price;
        book_bid_volume[stream] = q.bid_volume;
        have_bid[stream] = 1;
    }
    if (q.has_ask)
    {
        book_ask_price[stream] = q.ask_price;
        book_ask_volume[stream] = q.ask_volume;
        have_ask[stream] = 1;
    }
    if (!have_bid[stream] || !have_ask[stream])
        return false;

    long long bid_price = book_bid_price[stream];
    long long ask_price = book_ask_price[stream];
    long long mid_times_2 = bid_price + ask_price;

    // prices are kept as 2*mid so everything stays integer
    alma_vector_t history = vector_shift_in(mid_history[stream], mid_times_2);
    mid_history[stream] = history;
    if (history_filled[stream] < ALMA_WINDOW)
        history_filled[stream]++;

    if (cooldown_left[stream] > 0)
    {
        cooldown_left[stream]--;
        return false;
    }
    if (history_filled[stream] < ALMA_WINDOW)
        return false;
    if (ask_price <= bid_price)
        return false;

    const alma_vector_t weights(std::array<alma_term_t, ALMA_WINDOW>{{ALMA_WEIGHT_LIST}});
    alma_vector_t products = history * weights;
    long long alma_scaled = products.reduce_add();
    long long deviation_scaled = mid_times_2 * ALMA_SCALE - alma_scaled;
    long long threshold_scaled = 2LL * THRESHOLD_CENTS * ALMA_SCALE;

    // order book imbalance in percent, positive when the bid side is bigger
    ap_uint<22> total_volume = book_bid_volume[stream] + book_ask_volume[stream];
    if (total_volume == 0)
        return false;
    ap_int<29> volume_difference_x100 =
        (ap_int<22>(book_bid_volume[stream]) - ap_int<22>(book_ask_volume[stream])) * 100;
    ap_int<8> imbalance_percent = volume_difference_x100 / ap_int<23>(total_volume);
    bool bid_heavier = imbalance_percent >= MIN_IMBALANCE_PERCENT;
    bool ask_heavier = imbalance_percent <= -MIN_IMBALANCE_PERCENT;

    int side = 0;
    if (deviation_scaled < -threshold_scaled && bid_heavier && position[stream] + ORDER_QUANTITY <= MAX_POSITION)
        side = SIDE_BUY;
    else if (deviation_scaled > threshold_scaled && ask_heavier && position[stream] - ORDER_QUANTITY >= -MAX_POSITION)
        side = SIDE_SELL;
    if (side == 0)
        return false;

    position[stream] += (side == SIDE_BUY) ? ORDER_QUANTITY : -ORDER_QUANTITY;
    cooldown_left[stream] = COOLDOWN_QUOTES;

    order.type = ORDER_TYPE;
    order.side = side;
    order.stream = stream;
    order.order_id = next_order_id++;
    order.ts_ns = q.timestamp_ns;
    order.price = (side == SIDE_BUY) ? (unsigned int)ask_price : (unsigned int)bid_price;
    order.quantity = ORDER_QUANTITY;
    order.quote_sequence = q.message_id;
    order.position = position[stream];
    return true;
}

struct raw_token
{
    message_t message;
    int too_long;
};
struct quote_token
{
    int valid;
    quote q;
};
struct order_token
{
    int valid;
    hft_order order;
};

static void collect(hls::stream<axis_packet> &network_to_kernel, hls::stream<raw_token> &out)
{
    raw_token token;
    token.message = 0;
    token.too_long = 0;
    for (int beat = 0; beat < 64; beat++)
    {
        axis_packet in = network_to_kernel.read();
        if (beat < MAX_BEATS)
            token.message.range(512 * beat + 511, 512 * beat) = in.data;
        else
            token.too_long = 1;
        if (in.last)
            break;
    }
    out.write(token);
}

#define STREAM_WAITING 0
#define STREAM_RUNNING 1
#define STREAM_ENDED 2

static void parse(hls::stream<raw_token> &in, hls::stream<quote_token> &out, unsigned int run_id,
                  unsigned int *received_count, unsigned int *dropped_count, unsigned int *stream_status,
                  unsigned int *ignored_count)
{
    static unsigned int received_messages = 0;
    static unsigned int dropped_messages = 0;
    static unsigned int ignored_messages = 0;
    static unsigned int status = STREAM_WAITING;
    static unsigned int counted_run_id = 0;
    if (counted_run_id != run_id)
    {
        received_messages = 0;
        dropped_messages = 0;
        ignored_messages = 0;
        status = STREAM_WAITING;
        counted_run_id = run_id;
    }
    raw_token token = in.read();
    quote_token result;
    result.valid = 0;
    // CONNECT starts the stream, DISCONNECT ends it, quotes outside are ignored
    int message_type = byte_at(token.message, 1);
    if (!token.too_long && byte_at(token.message, 0) >= 2 && message_type == MQTTSN_CONNECT)
    {
        if (status == STREAM_WAITING)
            status = STREAM_RUNNING;
    }
    else if (!token.too_long && byte_at(token.message, 0) == 2 && message_type == MQTTSN_DISCONNECT)
    {
        if (status == STREAM_RUNNING)
            status = STREAM_ENDED;
    }
    else if (token.too_long || !parse_quote(token.message, result.q))
    {
        dropped_messages++;
    }
    else if (status != STREAM_RUNNING)
    {
        ignored_messages++;
    }
    else
    {
        result.valid = 1;
        received_messages++;
    }
    *received_count = received_messages;
    *dropped_count = dropped_messages;
    *stream_status = status;
    *ignored_count = ignored_messages;
    out.write(result);
}

static void trade(hls::stream<quote_token> &in, hls::stream<order_token> &out, unsigned int run_id,
                  unsigned int *order_count)
{
    static unsigned int orders_sent = 0;
    static unsigned int counted_run_id = 0;
    if (counted_run_id != run_id)
    {
        orders_sent = 0;
        next_order_id = 1;
        counted_run_id = run_id;
    }
    quote_token token = in.read();
    order_token result;
    result.valid = 0;
    if (token.valid)
    {
        if (strategy(token.q, run_id, result.order))
        {
            result.valid = 1;
            orders_sent++;
        }
    }
    *order_count = orders_sent;
    out.write(result);
}

static void send(hls::stream<order_token> &in, hls::stream<axis_packet> &kernel_to_network)
{
    order_token token = in.read();
    if (token.valid)
    {
        axis_packet out;
        out.data = 0;
        out.data.range(255, 0) = order_pack(token.order);
        out.keep = 0xFFFFFFFF;
        out.strb = 0xFFFFFFFF;
        out.user = 0;
        out.id = 0;
        out.dest = TRANSMIT_SOCKET;
        out.last = 1;
        kernel_to_network.write(out);
    }
}

// free running: collect -> parse -> trade -> send, one datagram at a time
extern "C"
{
void krnl_hft(hls::stream<axis_packet> &network_to_kernel, hls::stream<axis_packet> &kernel_to_network,
              unsigned int run_id, unsigned int *received_count, unsigned int *order_count, unsigned int *dropped_count,
              unsigned int *stream_status, unsigned int *ignored_count)
{
#pragma HLS INTERFACE axis port = network_to_kernel
#pragma HLS INTERFACE axis port = kernel_to_network
#pragma HLS INTERFACE s_axilite port = run_id bundle = control
#pragma HLS INTERFACE s_axilite port = received_count bundle = control
#pragma HLS INTERFACE s_axilite port = order_count bundle = control
#pragma HLS INTERFACE s_axilite port = dropped_count bundle = control
#pragma HLS INTERFACE s_axilite port = stream_status bundle = control
#pragma HLS INTERFACE s_axilite port = ignored_count bundle = control
#pragma HLS INTERFACE ap_ctrl_none port = return
#pragma HLS stable variable = run_id
#pragma HLS DATAFLOW

    hls::stream<raw_token> raw_stream;
    hls::stream<quote_token> quote_stream;
    hls::stream<order_token> order_stream;
    collect(network_to_kernel, raw_stream);
    parse(raw_stream, quote_stream, run_id, received_count, dropped_count, stream_status, ignored_count);
    trade(quote_stream, order_stream, run_id, order_count);
    send(order_stream, kernel_to_network);
}
}
