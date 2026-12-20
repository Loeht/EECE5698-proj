#pragma once
// Shared by tickgen_host and tickgen_sw: reads the top-of-book CSV and builds the message schedule.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <queue>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>
#include "../../HFT_kernel/src/mqttsn_tick.h"

struct TobTick
{
    uint64_t ts_ns;
    uint32_t bid_px, bid_sz, ask_px, ask_sz;
};
struct MsgSlot
{
    uint8_t b[SLOT_BYTES];
};
struct QuoteInfo
{
    uint64_t send_ns, ts_ns;
    uint32_t bid_px, bid_sz, ask_px, ask_sz;
    uint16_t stream, msg_id;
};

#define QUOTE_SYMBOL "AMD"
#define CLIENT_ID "tickgen"
// the first quote goes out this long after the kernel starts
#define FIRST_QUOTE_NS 100000

// "171.5" -> 17150
static inline uint32_t parse_cents(const std::string &text)
{
    uint32_t cents = (uint32_t)strtoul(text.c_str(), nullptr, 10) * 100;
    size_t dot = text.find('.');
    if (dot != std::string::npos)
    {
        std::string decimals = text.substr(dot + 1) + "00";
        cents += (uint32_t)strtoul(decimals.substr(0, 2).c_str(), nullptr, 10);
    }
    return cents;
}

// CSV columns: ts_ns,bid_px,bid_sz,ask_px,ask_sz
static inline std::vector<TobTick> tob_read_csv(const std::string &path)
{
    std::ifstream file(path);
    if (!file)
        throw std::runtime_error("cannot open " + path);
    std::vector<TobTick> ticks;
    std::string line;
    while (std::getline(file, line))
    {
        if (line.empty() || !isdigit((unsigned char)line[0]))
            continue;
        std::string column[5];
        std::stringstream fields(line);
        for (std::string &c : column)
            std::getline(fields, c, ',');
        TobTick tick{strtoull(column[0].c_str(), nullptr, 10), parse_cents(column[1]),
                     (uint32_t)strtoul(column[2].c_str(), nullptr, 10), parse_cents(column[3]),
                     (uint32_t)strtoul(column[4].c_str(), nullptr, 10)};
        if (!ticks.empty() && tick.ts_ns < ticks.back().ts_ns)
            tick.ts_ns = ticks.back().ts_ns;
        ticks.push_back(tick);
    }
    return ticks;
}

// the ticks in the first len_ns of the file
static inline std::vector<TobTick> tob_first(const std::vector<TobTick> &ticks, uint64_t len_ns)
{
    const uint64_t end = ticks.front().ts_ns + len_ns;
    std::vector<TobTick> first;
    for (const TobTick &tick : ticks)
        if (tick.ts_ns < end)
            first.push_back(tick);
    return first;
}

static inline double tob_mean_gap(const std::vector<TobTick> &ticks)
{
    return ticks.size() < 2 ? 0.0 : double(ticks.back().ts_ns - ticks.front().ts_ns) / double(ticks.size() - 1);
}

static inline uint64_t tob_ns_per_cycle_q16(double clk_mhz, double speed)
{
    return (uint64_t)(1000.0 / clk_mhz * speed * 65536.0 + 0.5);
}

static inline std::string price_text(uint32_t cents)
{
    char text[24];
    snprintf(text, sizeof text, "%u.%02u", cents / 100, cents % 100);
    return text;
}

// protobuf length-delimited field
static inline void add_field(std::vector<uint8_t> &out, int field, const std::string &data)
{
    out.push_back((uint8_t)(field << 3 | PB_WIRE_LENGTH_DELIMITED));
    for (uint64_t n = data.size();; n >>= 7)
    {
        if (n < 0x80)
        {
            out.push_back((uint8_t)n);
            break;
        }
        out.push_back((uint8_t)(n | 0x80));
    }
    out.insert(out.end(), data.begin(), data.end());
}

static inline std::string encode_side(uint32_t price, uint32_t size)
{
    std::vector<uint8_t> side;
    add_field(side, SIDE_FIELD_PRICE, price_text(price));
    add_field(side, SIDE_FIELD_SIZE, std::to_string(size));
    return std::string(side.begin(), side.end());
}

static inline std::vector<uint8_t> quote_encode(const QuoteInfo &q)
{
    std::vector<uint8_t> body;
    add_field(body, 1, QUOTE_SYMBOL); // field 1, the kernel skips it
    add_field(body, QUOTE_FIELD_TIMESTAMP, std::to_string(q.ts_ns));
    add_field(body, QUOTE_FIELD_ASK, encode_side(q.ask_px, q.ask_sz));
    add_field(body, QUOTE_FIELD_BID, encode_side(q.bid_px, q.bid_sz));
    const uint16_t topic = q.stream + 1;
    std::vector<uint8_t> message = {0,
                                    MQTTSN_PUBLISH,
                                    MQTTSN_FLAGS,
                                    (uint8_t)(topic >> 8),
                                    (uint8_t)topic,
                                    (uint8_t)(q.msg_id >> 8),
                                    (uint8_t)q.msg_id};
    message.insert(message.end(), body.begin(), body.end());
    message[0] = (uint8_t)message.size();
    return message;
}

static inline std::vector<uint8_t> mqttsn_connect()
{
    std::vector<uint8_t> message = {0, MQTTSN_CONNECT, MQTTSN_CONNECT_FLAGS, MQTTSN_PROTOCOL_ID, 0, 0};
    const std::string client_id = CLIENT_ID;
    message.insert(message.end(), client_id.begin(), client_id.end());
    message[0] = (uint8_t)message.size();
    return message;
}

static inline std::vector<uint8_t> mqttsn_disconnect()
{
    return {2, MQTTSN_DISCONNECT};
}

static inline MsgSlot message_slot(const std::vector<uint8_t> &message, uint64_t send_ns)
{
    MsgSlot slot{};
    memcpy(slot.b, message.data(), message.size());
    for (int b = 0; b < 8; b++)
        slot.b[SLOT_TS_OFFSET + b] = (uint8_t)(send_ns >> (8 * b));
    return slot;
}

static inline uint64_t slot_send_ns(const MsgSlot &slot)
{
    uint64_t send_ns = 0;
    for (int b = 0; b < 8; b++)
        send_ns |= (uint64_t)slot.b[SLOT_TS_OFFSET + b] << (8 * b);
    return send_ns;
}

// send time of tick i on a stream
static inline uint64_t quote_send_ns(const std::vector<TobTick> &series, uint64_t stagger_ns, int stream, size_t i)
{
    return FIRST_QUOTE_NS + (series[i].ts_ns - series.front().ts_ns) + (uint64_t)stream * stagger_ns;
}

// Every stream replays the same series, offset by stagger_ns. Merged in send order.
static inline std::vector<MsgSlot> quote_build_events(const std::vector<TobTick> &series, int streams,
                                                      uint64_t stagger_ns, std::vector<QuoteInfo> *info = nullptr)
{
    std::vector<MsgSlot> messages;
    if (info)
        info->clear();
    typedef std::pair<uint64_t, int> Next; // send time, stream
    std::priority_queue<Next, std::vector<Next>, std::greater<Next>> next;
    std::vector<size_t> next_tick(streams, 0);
    std::vector<uint16_t> msg_id(streams, 0);
    for (int stream = 0; stream < streams; stream++)
        next.push({quote_send_ns(series, stagger_ns, stream, 0), stream});
    while (!next.empty())
    {
        const uint64_t send_ns = next.top().first;
        const int stream = next.top().second;
        next.pop();
        const TobTick &tick = series[next_tick[stream]++];
        QuoteInfo q{send_ns,     tick.ts_ns,  tick.bid_px,      tick.bid_sz,
                    tick.ask_px, tick.ask_sz, (uint16_t)stream, ++msg_id[stream]};
        messages.push_back(message_slot(quote_encode(q), send_ns));
        if (info)
            info->push_back(q);
        if (next_tick[stream] < series.size())
            next.push({quote_send_ns(series, stagger_ns, stream, next_tick[stream]), stream});
    }
    return messages;
}

// CONNECT before the first quote, DISCONNECT 1 us after the last
static inline void add_stream_control(std::vector<MsgSlot> &messages)
{
    uint64_t first = slot_send_ns(messages.front()), last = slot_send_ns(messages.back());
    messages.insert(messages.begin(), message_slot(mqttsn_connect(), first / 2));
    messages.push_back(message_slot(mqttsn_disconnect(), last + 1000));
}

struct OrderRecord
{
    uint32_t order_id, price, quantity, quote_sequence;
    int32_t position;
    uint64_t ts_ns;
    uint16_t stream;
    uint8_t type, side;
};

static inline OrderRecord order_decode(const uint8_t *bytes)
{
    OrderRecord r;
    r.type = bytes[0];
    r.side = bytes[1];
    memcpy(&r.stream, bytes + 2, 2);
    memcpy(&r.order_id, bytes + 4, 4);
    memcpy(&r.ts_ns, bytes + 8, 8);
    memcpy(&r.price, bytes + 16, 4);
    memcpy(&r.quantity, bytes + 20, 4);
    memcpy(&r.quote_sequence, bytes + 24, 4);
    memcpy(&r.position, bytes + 28, 4);
    return r;
}

static inline const char *side_name(uint8_t side)
{
    if (side == SIDE_BUY)
        return "BUY";
    if (side == SIDE_SELL)
        return "SELL";
    return "?";
}

// trades CSVs hold only these columns so CPU and FPGA files can be diffed directly
#define TRADES_CSV_COLUMNS "order_id,stream,side,price,quantity,position,quote_sequence,quote_ts_ns\n"
#define LATENCY_CSV_COLUMNS "order_id,quote_sent_ns,order_arrival_ns,round_trip_ns\n"

static inline void trades_csv_row(FILE *f, const OrderRecord &r)
{
    fprintf(f, "%u,%u,%s,%u.%02u,%u,%d,%u,%llu\n", r.order_id, r.stream, side_name(r.side), r.price / 100,
            r.price % 100, r.quantity, r.position, r.quote_sequence, (unsigned long long)r.ts_ns);
}

static inline void print_latency(const char *what, std::vector<uint64_t> samples)
{
    if (samples.empty())
    {
        printf("%s: no samples\n", what);
        return;
    }
    std::sort(samples.begin(), samples.end());
    double sum = 0;
    for (uint64_t x : samples)
        sum += (double)x;
    const size_t n = samples.size();
    printf("%s (%zu): min %llu ns, mean %.0f ns, median %llu ns, p99 %llu ns, max %llu ns\n", what, n,
           (unsigned long long)samples.front(), sum / n, (unsigned long long)samples[n / 2],
           (unsigned long long)samples[std::min(n - 1, (size_t)(n * 0.99))], (unsigned long long)samples.back());
}
