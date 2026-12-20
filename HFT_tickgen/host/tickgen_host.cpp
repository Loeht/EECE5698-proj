// Host for the tick generator card. Builds the quote feed from the CSV, runs krnl_tickgen,
// then matches the orders that came back to the quotes and writes the trades CSV.
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#include <thread>
#include <unistd.h>
#include <vnx/cmac.hpp>
#include <vnx/networklayer.hpp>
#include <xrt/xrt_bo.h>
#include <xrt/xrt_device.h>
#include <xrt/xrt_kernel.h>
#include "tob_events.hpp"
#include "../src/tickgen_params.h"

// Ctrl-C while the kernel runs leaves a pending run on the card, so wait it out instead
static volatile sig_atomic_t g_kernel_running = 0;
static void on_sigint(int)
{
    if (g_kernel_running)
    {
        const char msg[] = "\nwaiting for the kernel to finish\n";
        ssize_t written = write(1, msg, sizeof msg - 1);
        (void)written;
        return;
    }
    _exit(130);
}

static size_t page_round(size_t bytes)
{
    return (bytes + 4095) / 4096 * 4096;
}

// reading never-written DDR after a reset fails, so clear the buffer first
static void zero_on_card(xrt::bo &bo)
{
    std::vector<uint8_t> zeros(bo.size(), 0);
    bo.write(zeros.data(), zeros.size(), 0);
    bo.sync(XCL_BO_SYNC_BO_TO_DEVICE);
}

static const char CSV_PATH[] = "AMD_sip_2026-12-10_0930-0945.csv";
static const char TRADES_PATH[] = "fpga_trades.csv";
static const char LATENCY_PATH[] = "fpga_latency.csv";
static const int UDP_PORT = 62781;
static const double SECONDS = 60;

static void usage(const char *p)
{
    fprintf(stderr,
            "usage: %s <xclbin> --dest-ip IP [--my-ip 10.1.212.101] [--streams 100] [--speed 1]\n"
            "       (reads AMD_sip_2026-12-10_0930-0945.csv from this folder)\n",
            p);
    exit(1);
}

int main(int argc, char **argv)
{
    if (argc < 2 || argv[1][0] == '-')
        usage(argv[0]);
    const std::string xclbin = argv[1];
    std::string my_ip = "10.1.212.101", dest_ip;
    int streams = 100;
    double speed = 1;
    for (int i = 2; i < argc; i++)
    {
        std::string a = argv[i];
        if (i + 1 >= argc)
            usage(argv[0]);
        std::string v = argv[++i];
        if (a == "--my-ip")
            my_ip = v;
        else if (a == "--dest-ip")
            dest_ip = v;
        else if (a == "--streams")
            streams = std::stoi(v);
        else if (a == "--speed")
            speed = std::stod(v);
        else
            usage(argv[0]);
    }
    if (streams < 1 || streams > 65535 || speed <= 0 || dest_ip.empty())
        usage(argv[0]);

    std::vector<TobTick> series = tob_first(tob_read_csv(CSV_PATH), (uint64_t)(SECONDS * 1e9));
    const uint64_t stagger = (uint64_t)(tob_mean_gap(series) / streams);
    std::vector<QuoteInfo> info;
    std::vector<MsgSlot> messages = quote_build_events(series, streams, stagger, &info);
    add_stream_control(messages);
    printf("tickgen_host: %d streams, %zu quotes, %.1f s at %gx to %s:%d\n", streams, info.size(),
           slot_send_ns(messages.back()) * 1e-9 / speed, speed, dest_ip.c_str(), UDP_PORT);

    const uint64_t ns_per_cycle_q16 = tob_ns_per_cycle_q16(CLOCK_MHZ, speed);

    xrt::device device(0);
    auto uuid = device.load_xclbin(xclbin);
    std::this_thread::sleep_for(std::chrono::seconds(1));

    auto cmac = vnx::CMAC(xrt::ip(device, uuid, "cmac_0:{cmac_0}"));
    cmac.set_rs_fec(false);
    bool up = false;
    for (int i = 0; i < 10 && !up; i++)
    {
        up = cmac.link_status()["rx_status"];
        if (!up)
            std::this_thread::sleep_for(std::chrono::seconds(1));
    }
    if (!up)
    {
        printf("link DOWN\n");
        return 1;
    }

    auto network = vnx::Networklayer(xrt::ip(device, uuid, "networklayer:{networklayer_0}"));
    network.update_ip_address(my_ip);
    network.configure_socket(0, dest_ip, UDP_PORT, UDP_PORT, true);
    network.populate_socket_table();
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    network.arp_discovery();
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    network.arp_discovery();
    bool resolved = false;
    for (auto &e : network.read_arp_table(255))
        if (e.second.second == dest_ip)
            resolved = true;
    if (!resolved)
    {
        printf("no ARP reply from %s\n", dest_ip.c_str());
        return 1;
    }

    auto kernel = xrt::kernel(device, uuid, "krnl_tickgen");
    // streams count as arguments too (k2n = 4, orders_in = 5)
    enum
    {
        ARG_EVENTS = 0,
        ARG_STATS = 1,
        ARG_SENT_NS = 2,
        ARG_ORDER_LOG = 3,
        ARG_N_MSGS = 6,
        ARG_NS_PER_CYCLE_Q16 = 7
    };
    const size_t sent_bytes = messages.size() * 8, log_bytes = (size_t)(MAX_ORDERS + 1) * 64;
    xrt::bo messages_bo(device, page_round(messages.size() * SLOT_BYTES), kernel.group_id(ARG_EVENTS));
    xrt::bo stats_bo(device, 4096, kernel.group_id(ARG_STATS));
    xrt::bo sent_bo(device, page_round(sent_bytes), kernel.group_id(ARG_SENT_NS));
    xrt::bo log_bo(device, page_round(log_bytes), kernel.group_id(ARG_ORDER_LOG));
    messages_bo.write(messages.data(), messages.size() * SLOT_BYTES, 0);
    messages_bo.sync(XCL_BO_SYNC_BO_TO_DEVICE);
    zero_on_card(stats_bo);
    zero_on_card(sent_bo);
    zero_on_card(log_bo);

    printf("sending...\n");
    fflush(stdout);
    auto t0 = std::chrono::steady_clock::now();
    const unsigned long long message_count = messages.size();
    xrt::run run(kernel);
    run.set_arg(ARG_EVENTS, messages_bo);
    run.set_arg(ARG_STATS, stats_bo);
    run.set_arg(ARG_SENT_NS, sent_bo);
    run.set_arg(ARG_ORDER_LOG, log_bo);
    run.set_arg(ARG_N_MSGS, message_count);
    run.set_arg(ARG_NS_PER_CYCLE_Q16, (unsigned long long)ns_per_cycle_q16);
    g_kernel_running = 1;
    signal(SIGINT, on_sigint);
    run.start();
    auto state = run.wait();
    g_kernel_running = 0;
    if (state != ERT_CMD_STATE_COMPLETED)
        printf("kernel run ended in state %d\n", (int)state);
    double wall = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    const double schedule_s = slot_send_ns(messages.back()) * 1e-9 / speed;
    // finishing way too early means the card still had an old run queued
    if (wall < 0.5 * schedule_s)
    {
        printf("kernel finished too early (old run still pending?), reset the card with xbutil reset\n");
        return 1;
    }

    uint64_t stats[3]; // messages sent, max late, total late
    stats_bo.sync(XCL_BO_SYNC_BO_FROM_DEVICE, sizeof stats, 0);
    stats_bo.read(stats, sizeof stats, 0);
    if (stats[0])
        printf("\nsent: %llu messages, late by max %.0f ns, mean %.1f ns\n", (unsigned long long)stats[0],
               stats[1] / speed, double(stats[2]) / stats[0] / speed);
    if (stats[0] != message_count)
        printf("expected %llu messages\n", message_count);
    if (stats[0] == 0)
        return 1;

    // sent[0] is the CONNECT, so quote i was sent at sent[i + 1]
    std::vector<uint64_t> sent(messages.size());
    sent_bo.sync(XCL_BO_SYNC_BO_FROM_DEVICE);
    sent_bo.read(sent.data(), sent_bytes, 0);
    for (uint64_t &t : sent)
        t = (uint64_t)(t / speed);
    uint64_t totals[8];
    log_bo.sync(XCL_BO_SYNC_BO_FROM_DEVICE, 4096, 0);
    log_bo.read(totals, 64, 0);
    uint64_t logged = totals[0], lost = totals[1], stale = totals[2], stored = std::min<uint64_t>(logged, MAX_ORDERS);
    std::vector<uint8_t> log(stored * 64);
    if (stored)
    {
        log_bo.sync(XCL_BO_SYNC_BO_FROM_DEVICE, page_round((stored + 1) * 64), 0);
        log_bo.read(log.data(), stored * 64, 64);
    }

    double quote_seconds = (sent[info.size()] - sent[1]) * 1e-9;
    printf("rate: %zu quotes in %.3f s = %.0f quotes/s\n", info.size(), quote_seconds, info.size() / quote_seconds);
    printf("orders: %llu (%.0f orders/s)", (unsigned long long)logged, logged / quote_seconds);
    if (lost)
        printf(", %llu lost", (unsigned long long)lost);
    if (stale)
        printf(", %llu stale", (unsigned long long)stale);
    if (logged > stored)
        printf(", %llu stored", (unsigned long long)stored);
    printf("\n");

    // match each order to the last quote with the same stream/sequence sent before it arrived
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
    for (uint64_t k = 0; k < stored; k++)
    {
        const uint8_t *rec = &log[k * 64];
        OrderRecord r = order_decode(rec);
        uint64_t clocks;
        memcpy(&clocks, rec + 32, 8);
        uint64_t arrival = (uint64_t)(((unsigned __int128)clocks * ns_per_cycle_q16 >> 16) / speed);
        auto it = by_key.find((uint32_t)r.stream << 16 | (r.quote_sequence & 0xFFFF));
        long long quote = -1;
        if (it != by_key.end())
            for (size_t i : it->second)
                if (sent[i + 1] <= arrival)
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
        uint64_t rtt = arrival - sent[quote + 1];
        round_trip.push_back(rtt);
        if (latency_csv)
            fprintf(latency_csv, "%u,%llu,%llu,%llu\n", r.order_id, (unsigned long long)sent[quote + 1],
                    (unsigned long long)arrival, (unsigned long long)rtt);
    }
    if (latency_csv)
        fclose(latency_csv);
    if (trades_csv)
    {
        fclose(trades_csv);
        printf("csv: %s (%llu orders), %s\n", TRADES_PATH, (unsigned long long)stored, LATENCY_PATH);
    }
    if (unmatched)
        printf("%zu orders did not match a quote\n", unmatched);
    print_latency("latency", round_trip);
    return stats[0] == message_count ? 0 : 1;
}
