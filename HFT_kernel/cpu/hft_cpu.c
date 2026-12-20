// CPU version of krnl_hft. Listens for the tick generator on UDP 62781, runs the same
// parser and strategy and sends orders back to whoever sent the quote.
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <math.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "../src/alma_weights.h"
#include "../src/mqttsn_tick.h"
#include "../src/strategy_params.h"

#define MAX_STREAMS 256
#define MAX_DATAGRAM 128
#define FIELD_MASK_21BIT 0x1FFFFF

static double alma_weights[ALMA_WINDOW];

// ALMA weights from the formula, normalized to sum to 1 (the kernel uses the same weights in 16-bit fixed point)
static void make_alma_weights(void)
{
    double center = ALMA_OFFSET * (ALMA_WINDOW - 1);
    double width = ALMA_WINDOW / ALMA_SIGMA;
    double sum = 0;
    for (int i = 0; i < ALMA_WINDOW; i++)
    {
        alma_weights[i] = exp(-(i - center) * (i - center) / (2 * width * width));
        sum += alma_weights[i];
    }
    for (int i = 0; i < ALMA_WINDOW; i++)
        alma_weights[i] /= sum;
}

struct quote
{
    int stream;
    int message_id;
    unsigned long long timestamp_ns;
    int has_bid, has_ask;
    uint32_t bid_price, bid_volume, ask_price, ask_volume;
};

struct stream_state
{
    uint32_t bid_price, ask_price, bid_volume, ask_volume;
    int have_bid, have_ask;
    double mid_history[ALMA_WINDOW];
    int history_filled;
    int position;
    int cooldown_left;
};
static struct stream_state streams[MAX_STREAMS];
static uint32_t next_order_id = 1;

enum parse_state
{
    EXPECT_TAG,
    EXPECT_LENGTH,
    READ_DIGITS
};

// price and size of an ask or bid while it is being parsed
struct side_fields
{
    uint32_t price, volume;
    int has_price, has_volume;
};

static void store_side(struct quote *q, int which, const struct side_fields *side)
{
    if (which == QUOTE_FIELD_ASK)
    {
        q->ask_price = side->price;
        q->ask_volume = side->volume;
        q->has_ask = 1;
    }
    else
    {
        q->bid_price = side->price;
        q->bid_volume = side->volume;
        q->has_bid = 1;
    }
}

// same decoder as the kernel, see parse_quote in kernel_hft.cpp
static int parse_quote(const uint8_t *m, int received_length, struct quote *q)
{
    if (received_length < MQTTSN_HDR_LEN || received_length > MAX_DATAGRAM)
        return 0;
    int length = m[0];
    if (length < MQTTSN_HDR_LEN || length > MQTTSN_MAX_LEN || length > received_length || m[1] != MQTTSN_PUBLISH)
        return 0;
    int topic = (m[3] << 8) | m[4];
    if (topic == 0 || topic > MAX_STREAMS)
        return 0;
    memset(q, 0, sizeof *q);
    q->stream = topic - 1;
    q->message_id = (m[5] << 8) | m[6];

    enum parse_state state = EXPECT_TAG;
    int malformed = 0;
    int field = 0; // field number from the last tag
    int data_left = 0; // digits left in the current field
    int side_left = 0; // bytes left in the ask / bid we are inside, 0 = not inside one
    int side_which = 0; // QUOTE_FIELD_ASK or QUOTE_FIELD_BID
    struct side_fields side = {0};
    unsigned long long value = 0;

    for (int i = MQTTSN_HDR_LEN; i < length; i++)
    {
        int byte = m[i];
        int in_side = side_left != 0;
        if (in_side)
            side_left--;
        int room = in_side ? side_left : length - i - 1; // bytes left after this one
        int field_done = 0;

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
                memset(&side, 0, sizeof side);
                state = EXPECT_TAG;
            }
            else if (byte == 0)
            {
                field_done = 1;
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
                field_done = 1;
                state = EXPECT_TAG;
            }
            break;
        }

        if (field_done)
        {
            if (!in_side && field == QUOTE_FIELD_TIMESTAMP)
                q->timestamp_ns = value;
            if (in_side && field == SIDE_FIELD_PRICE)
            {
                side.price = (uint32_t)(value & FIELD_MASK_21BIT); // 21 bits, as in the kernel
                side.has_price = 1;
            }
            if (in_side && field == SIDE_FIELD_SIZE)
            {
                side.volume = (uint32_t)(value & FIELD_MASK_21BIT);
                side.has_volume = 1;
            }
        }

        if (in_side && side_left == 0) // reached the end of the ask / bid
        {
            malformed |= state != EXPECT_TAG;
            if (side.has_price && side.has_volume)
                store_side(q, side_which, &side);
        }
    }
    return !malformed && state == EXPECT_TAG && side_left == 0 && (q->has_bid || q->has_ask);
}

// mean reversion against the ALMA of the mid price, filtered by book imbalance
static int strategy(const struct quote *q, uint8_t order[ORDER_BYTES])
{
    struct stream_state *s = &streams[q->stream];

    if (q->has_bid)
    {
        s->bid_price = q->bid_price;
        s->bid_volume = q->bid_volume;
        s->have_bid = 1;
    }
    if (q->has_ask)
    {
        s->ask_price = q->ask_price;
        s->ask_volume = q->ask_volume;
        s->have_ask = 1;
    }
    if (!s->have_bid || !s->have_ask)
        return 0;

    uint32_t bid_price = s->bid_price, ask_price = s->ask_price;
    double mid = (bid_price + ask_price) / 2.0;

    memmove(&s->mid_history[0], &s->mid_history[1], (ALMA_WINDOW - 1) * sizeof s->mid_history[0]);
    s->mid_history[ALMA_WINDOW - 1] = mid;
    if (s->history_filled < ALMA_WINDOW)
        s->history_filled++;

    if (s->cooldown_left > 0)
    {
        s->cooldown_left--;
        return 0;
    }
    if (s->history_filled < ALMA_WINDOW)
        return 0;
    if (ask_price <= bid_price)
        return 0;

    double alma = 0;
    for (int i = 0; i < ALMA_WINDOW; i++)
        alma += alma_weights[i] * s->mid_history[i];
    double deviation = mid - alma;

    double total_volume = (double)s->bid_volume + s->ask_volume;
    if (total_volume == 0)
        return 0;
    double imbalance_percent = ((double)s->bid_volume - s->ask_volume) * 100 / total_volume;
    int bid_heavier = imbalance_percent >= MIN_IMBALANCE_PERCENT;
    int ask_heavier = imbalance_percent <= -MIN_IMBALANCE_PERCENT;

    int side = 0;
    if (deviation < -THRESHOLD_CENTS && bid_heavier && s->position + ORDER_QUANTITY <= MAX_POSITION)
        side = SIDE_BUY;
    else if (deviation > THRESHOLD_CENTS && ask_heavier && s->position - ORDER_QUANTITY >= -MAX_POSITION)
        side = SIDE_SELL;
    if (!side)
        return 0;

    s->position += side == SIDE_BUY ? ORDER_QUANTITY : -ORDER_QUANTITY;
    s->cooldown_left = COOLDOWN_QUOTES;

    uint16_t stream = (uint16_t)q->stream;
    uint32_t order_id = next_order_id++;
    uint64_t ts_ns = q->timestamp_ns;
    uint32_t price = side == SIDE_BUY ? ask_price : bid_price;
    uint32_t quantity = ORDER_QUANTITY;
    uint32_t sequence = (uint32_t)q->message_id;
    int32_t position = s->position;
    // same little endian layout as order_pack() in hft_order.h
    uint8_t *o = order;
    o[0] = ORDER_TYPE;
    o[1] = (uint8_t)side;
    for (int b = 0; b < 2; b++)
        o[2 + b] = (uint8_t)(stream >> (8 * b));
    for (int b = 0; b < 4; b++)
        o[4 + b] = (uint8_t)(order_id >> (8 * b));
    for (int b = 0; b < 8; b++)
        o[8 + b] = (uint8_t)(ts_ns >> (8 * b));
    for (int b = 0; b < 4; b++)
        o[16 + b] = (uint8_t)(price >> (8 * b));
    for (int b = 0; b < 4; b++)
        o[20 + b] = (uint8_t)(quantity >> (8 * b));
    for (int b = 0; b < 4; b++)
        o[24 + b] = (uint8_t)(sequence >> (8 * b));
    for (int b = 0; b < 4; b++)
        o[28 + b] = (uint8_t)((uint32_t)position >> (8 * b));
    return 1;
}

struct trade
{
    uint8_t order[ORDER_BYTES];
    uint64_t receive_to_send_ns;
};

static uint32_t get_le(const uint8_t *p, int bytes)
{
    uint32_t v = 0;
    for (int b = 0; b < bytes; b++)
        v |= (uint32_t)p[b] << (8 * b);
    return v;
}

// trades only, so the file diffs cleanly against fpga_trades.csv; timings go to the latency file
static void write_trades_csv(FILE *f, FILE *lat, const struct trade *trades, size_t n)
{
    fprintf(f, "order_id,stream,side,price,quantity,position,quote_sequence,quote_ts_ns\n");
    fprintf(lat, "order_id,receive_to_send_ns\n");
    for (size_t i = 0; i < n; i++)
    {
        const uint8_t *o = trades[i].order;
        uint64_t ts = (uint64_t)get_le(o + 8, 4) | (uint64_t)get_le(o + 12, 4) << 32;
        uint32_t price = get_le(o + 16, 4);
        fprintf(f, "%u,%u,%s,%u.%02u,%u,%d,%u,%llu\n", get_le(o + 4, 4), get_le(o + 2, 2),
                o[1] == SIDE_BUY ? "BUY" : "SELL", price / 100, price % 100, get_le(o + 20, 4),
                (int32_t)get_le(o + 28, 4), get_le(o + 24, 4), (unsigned long long)ts);
        fprintf(lat, "%u,%llu\n", get_le(o + 4, 4), (unsigned long long)trades[i].receive_to_send_ns);
    }
}

static int compare_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

static void print_latency(const char *what, uint64_t *v, size_t n)
{
    if (!n)
    {
        printf("  %s: no samples\n", what);
        return;
    }
    qsort(v, n, sizeof *v, compare_u64);
    double sum = 0;
    for (size_t i = 0; i < n; i++)
        sum += (double)v[i];
    size_t p99 = (size_t)(n * 0.99);
    if (p99 >= n)
        p99 = n - 1;
    printf("  %s (%zu): min %llu ns, mean %.0f ns, median %llu ns, p99 %llu ns, max %llu ns\n", what, n,
           (unsigned long long)v[0], sum / n, (unsigned long long)v[n / 2], (unsigned long long)v[p99],
           (unsigned long long)v[n - 1]);
}

struct u64_list
{
    uint64_t *v;
    size_t n, cap;
};
static void u64_push(struct u64_list *l, uint64_t x)
{
    if (l->n == l->cap)
    {
        l->cap = l->cap ? 2 * l->cap : 1 << 16;
        l->v = realloc(l->v, l->cap * sizeof *l->v);
        if (!l->v)
        {
            perror("realloc");
            exit(1);
        }
    }
    l->v[l->n++] = x;
}

static volatile sig_atomic_t stop_requested = 0;
static void on_signal(int sig)
{
    (void)sig;
    stop_requested = 1;
}

static uint64_t now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static void usage(const char *program)
{
    fprintf(stderr, "usage: %s   (no options; listens on UDP port 62781, writes cpu_trades.csv here)\n", program);
    exit(2);
}

int main(int argc, char **argv)
{
    const int port = 62781;
    const char *trades_path = "cpu_trades.csv", *latency_path = "cpu_latency.csv";

    if (argc > 1)
        usage(argv[0]);
    make_alma_weights();

    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0)
    {
        perror("socket");
        return 1;
    }
    int buffer_bytes = 64 << 20; // big buffer so bursts don't get dropped
    setsockopt(sock, SOL_SOCKET, SO_RCVBUF, &buffer_bytes, sizeof buffer_bytes);
    struct sockaddr_in local = {0};
    local.sin_family = AF_INET;
    local.sin_port = htons((uint16_t)port);
    local.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(sock, (struct sockaddr *)&local, sizeof local) < 0)
    {
        perror("bind");
        return 1;
    }

    FILE *trades_file = fopen(trades_path, "w");
    if (!trades_file)
    {
        perror(trades_path);
        return 1;
    }
    FILE *latency_file = fopen(latency_path, "w");
    if (!latency_file)
    {
        perror(latency_path);
        return 1;
    }

    struct sigaction action = {0};
    action.sa_handler = on_signal; // no SA_RESTART so recvfrom wakes up on Ctrl-C
    sigaction(SIGINT, &action, NULL);
    sigaction(SIGTERM, &action, NULL);

    printf("hft_cpu: listening on UDP port %d, waiting for the start of stream\n", port);
    fflush(stdout);

    int status = 0; // 0 waiting, 1 running, 2 ended
    uint64_t stream_start = 0, stream_end = 0;
    unsigned long long ignored = 0;
    struct trade *trades = NULL;
    size_t trades_cap = 0;
    struct u64_list latencies = {0}, process_times = {0};
    unsigned long long received = 0, orders = 0, dropped = 0, send_errors = 0;
    uint64_t start = now_ns();
    uint8_t buffer[2048], order[ORDER_BYTES];

    while (!stop_requested)
    {
        struct sockaddr_in sender;
        socklen_t sender_length = sizeof sender;
        ssize_t n = recvfrom(sock, buffer, sizeof buffer, 0, (struct sockaddr *)&sender, &sender_length);
        uint64_t t_received = now_ns();
        if (n >= 2 && buffer[1] == MQTTSN_CONNECT && buffer[0] >= 2)
        {
            if (status == 0)
            {
                status = 1;
                stream_start = t_received;
                printf("start of stream\n");
                fflush(stdout);
            }
        }
        else if (n == 2 && buffer[0] == 2 && buffer[1] == MQTTSN_DISCONNECT)
        {
            if (status == 1)
            {
                status = 2;
                stream_end = t_received;
                printf("end of stream\n");
                break;
            }
        }
        else if (n >= 0)
        {
            struct quote q;
            int has_order = 0;
            if (!parse_quote(buffer, (int)n, &q))
            {
                dropped++;
            }
            else if (status != 1)
            {
                ignored++;
                continue;
            }
            else
            {
                received++;
                has_order = strategy(&q, order);
            }
            uint64_t t_processed = now_ns(), process = t_processed - t_received;
            u64_push(&process_times, process);
            if (has_order)
            {
                if (sendto(sock, order, ORDER_BYTES, 0, (const struct sockaddr *)&sender, sizeof sender) != ORDER_BYTES)
                    send_errors++;
                uint64_t latency = now_ns() - t_received;
                u64_push(&latencies, latency);
                if (orders == trades_cap)
                {
                    trades_cap = trades_cap ? 2 * trades_cap : 4096;
                    trades = realloc(trades, trades_cap * sizeof *trades);
                    if (!trades)
                    {
                        perror("realloc");
                        return 1;
                    }
                }
                memcpy(trades[orders].order, order, ORDER_BYTES);
                trades[orders].receive_to_send_ns = latency;
                orders++;
            }
        }
        else if (errno != EINTR)
        {
            perror("recvfrom");
            break;
        }
    }

    double seconds = (now_ns() - start) / 1e9;
    printf("\nhft_cpu: %.1f s, %llu quotes, %llu orders, %llu dropped, %llu ignored, %llu send errors\n", seconds,
           received, orders, dropped, ignored, send_errors);
    if (status == 2)
    {
        double stream_seconds = (stream_end - stream_start) / 1e9;
        printf("  time: %.6f s\n", stream_seconds);
        printf("  throughput: %.0f quotes/s, %.0f orders/s\n", received / stream_seconds, orders / stream_seconds);
    }
    else
    {
        printf("  stopped before the end of stream\n");
    }
    print_latency("processing", process_times.v, process_times.n);
    print_latency("latency   ", latencies.v, latencies.n);
    write_trades_csv(trades_file, latency_file, trades, orders);
    fclose(latency_file);
    fclose(trades_file);
    printf("  csv: %s (%llu orders), %s\n", trades_path, orders, latency_path);
    close(sock);
    return 0;
}
