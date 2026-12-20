// Software tick generator for testing hft_cpu without the FPGA. Same feed as tickgen_host,
// sent over a normal UDP socket.
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#include <thread>
#include "tob_events.hpp"

static uint64_t now_ns()
{
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static void usage(const char *p)
{
    fprintf(stderr,
            "usage: %s [--dest-ip 127.0.0.1] [--streams 100] [--speed 1]\n"
            "       (reads AMD_sip_2026-12-10_0930-0945.csv from this folder)\n",
            p);
    exit(1);
}

struct Received
{
    uint8_t order[ORDER_BYTES];
    uint64_t arrival_ns;
};

struct ReceiverArgs
{
    int sock;
    std::atomic<bool> *stop;
    std::vector<Received> *received;
};

// runs on its own thread so sending isn't held up
static void receive_orders(ReceiverArgs *args)
{
    uint8_t buffer[2048];
    while (!args->stop->load())
    {
        ssize_t n = recv(args->sock, buffer, sizeof buffer, 0);
        uint64_t t = now_ns();
        if (n == ORDER_BYTES && buffer[0] == ORDER_TYPE)
        {
            Received r;
            memcpy(r.order, buffer, ORDER_BYTES);
            r.arrival_ns = t;
            args->received->push_back(r);
        }
    }
}

static const char CSV_PATH[] = "AMD_sip_2026-12-10_0930-0945.csv";
static const char TRADES_PATH[] = "cpu_roundtrip_trades.csv";
static const char LATENCY_PATH[] = "cpu_roundtrip_latency.csv";
static const int DEST_PORT = 62781;
static const int SRC_PORT = 62782;
static const double SECONDS = 60;
static const double LISTEN_MS = 100;

int main(int argc, char **argv)
{
    std::string dest_ip = "127.0.0.1";
    int streams = 100;
    double speed = 1;
    for (int i = 1; i < argc; i++)
    {
        std::string a = argv[i];
        if (i + 1 >= argc)
            usage(argv[0]);
        std::string v = argv[++i];
        if (a == "--dest-ip")
            dest_ip = v;
        else if (a == "--streams")
            streams = std::stoi(v);
        else if (a == "--speed")
            speed = std::stod(v);
        else
            usage(argv[0]);
    }
    if (streams < 1 || streams > 65535 || speed <= 0)
        usage(argv[0]);

    std::vector<TobTick> series = tob_first(tob_read_csv(CSV_PATH), (uint64_t)(SECONDS * 1e9));
    const uint64_t stagger = (uint64_t)(tob_mean_gap(series) / streams);
    std::vector<QuoteInfo> info;
    std::vector<MsgSlot> messages = quote_build_events(series, streams, stagger, &info);
    add_stream_control(messages);
    printf("tickgen_sw: %d streams, %zu quotes, %.1f s at %gx to %s:%d\n", streams, info.size(),
           slot_send_ns(messages.back()) * 1e-9 / speed, speed, dest_ip.c_str(), DEST_PORT);

    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0)
    {
        perror("socket");
        return 1;
    }
    int buffer_bytes = 16 << 20;
    setsockopt(sock, SOL_SOCKET, SO_RCVBUF, &buffer_bytes, sizeof buffer_bytes);
    setsockopt(sock, SOL_SOCKET, SO_SNDBUF, &buffer_bytes, sizeof buffer_bytes);
    timeval timeout = {0, 10000};
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout);
    sockaddr_in local{}, dest{};
    local.sin_family = AF_INET;
    local.sin_port = htons((uint16_t)SRC_PORT);
    local.sin_addr.s_addr = INADDR_ANY;
    if (bind(sock, (sockaddr *)&local, sizeof local) < 0)
    {
        perror("bind");
        return 1;
    }
    dest.sin_family = AF_INET;
    dest.sin_port = htons((uint16_t)DEST_PORT);
    if (inet_pton(AF_INET, dest_ip.c_str(), &dest.sin_addr) != 1)
    {
        fprintf(stderr, "bad --dest-ip\n");
        return 1;
    }

    std::atomic<bool> stop_receiving(false);
    std::vector<Received> received;
    received.reserve(1 << 20);
    // orders come back on a separate thread so sending isn't held up
    ReceiverArgs receiver_args = {sock, &stop_receiving, &received};
    void (*receiver_function)(ReceiverArgs *) = receive_orders;
    std::thread receiver(receiver_function, &receiver_args);

    std::vector<uint64_t> sent(messages.size());
    uint64_t max_late = 0, send_errors = 0;
    const uint64_t t0 = now_ns();
    for (size_t i = 0; i < messages.size(); i++)
    {
        uint64_t due = t0 + (uint64_t)(slot_send_ns(messages[i]) / speed), t;
        while ((t = now_ns()) < due)
        {
        } // busy wait, sleep is too coarse
        max_late = std::max(max_late, t - due);
        if (sendto(sock, messages[i].b, messages[i].b[0], 0, (sockaddr *)&dest, sizeof dest) != messages[i].b[0])
            send_errors++;
        sent[i] = t;
    }
    const uint64_t t_end = now_ns();
    std::this_thread::sleep_for(std::chrono::microseconds((long long)(LISTEN_MS * 1000)));
    stop_receiving = true;
    receiver.join();
    close(sock);

    double quote_seconds = (sent[info.size()] - sent[1]) * 1e-9;
    printf("sent: %zu messages in %.3f s, %llu errors, late by max %.1f us\n", messages.size(), (t_end - t0) * 1e-9,
           (unsigned long long)send_errors, max_late * 1e-3);
    printf("rate: %zu quotes in %.3f s = %.0f quotes/s\n", info.size(), quote_seconds, info.size() / quote_seconds);
    printf("orders: %zu (%.0f orders/s)\n", received.size(), received.size() / quote_seconds);

    std::map<uint32_t, std::vector<size_t>> by_key;
    for (size_t i = 0; i < info.size(); i++)
        by_key[(uint32_t)info[i].stream << 16 | info[i].msg_id].push_back(i);
    FILE *trades_csv = fopen(TRADES_PATH, "w");
    if (!trades_csv)
        perror(TRADES_PATH);
    FILE *latency_csv = fopen(LATENCY_PATH, "w");
    if (!latency_csv)
        perror(LATENCY_PATH);
    if (trades_csv)
        fprintf(trades_csv, TRADES_CSV_COLUMNS);
    if (latency_csv)
        fprintf(latency_csv, LATENCY_CSV_COLUMNS);
    std::vector<uint64_t> round_trip;
    size_t unmatched = 0;
    for (const Received &rec : received)
    {
        OrderRecord r = order_decode(rec.order);
        uint64_t arrival = rec.arrival_ns - t0;
        auto it = by_key.find((uint32_t)r.stream << 16 | (r.quote_sequence & 0xFFFF));
        long long quote = -1;
        if (it != by_key.end())
            for (size_t i : it->second)
                if (sent[i + 1] <= rec.arrival_ns)
                    quote = (long long)i;
        if (trades_csv)
            trades_csv_row(trades_csv, r);
        if (quote < 0)
        {
            unmatched++;
            if (latency_csv)
                fprintf(latency_csv, "%u,,%llu,\n", r.order_id, (unsigned long long)arrival);
            continue;
        }
        uint64_t rtt = rec.arrival_ns - sent[quote + 1];
        round_trip.push_back(rtt);
        if (latency_csv)
            fprintf(latency_csv, "%u,%llu,%llu,%llu\n", r.order_id, (unsigned long long)(sent[quote + 1] - t0),
                    (unsigned long long)arrival, (unsigned long long)rtt);
    }
    if (latency_csv)
        fclose(latency_csv);
    if (trades_csv)
    {
        fclose(trades_csv);
        printf("csv: %s (%zu orders), %s\n", TRADES_PATH, received.size(), LATENCY_PATH);
    }
    if (unmatched)
        printf("%zu orders did not match a quote\n", unmatched);
    print_latency("latency", round_trip);
    return 0;
}
