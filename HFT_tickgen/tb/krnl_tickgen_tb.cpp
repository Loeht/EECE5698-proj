// C sim testbench for krnl_tickgen: checks the bytes sent, the send times and the stats.
#include <cstdio>
#include <cstring>
#include <vector>
#include "ap_axi_sdata.h"
#include "ap_int.h"
#include "hls_stream.h"
#include "../host/tob_events.hpp"
#include "../src/tickgen_params.h"

typedef ap_axiu<512, 1, 1, 16> pkt;
typedef ap_axiu<256, 0, 0, 0> order_pkt;
extern "C" void krnl_tickgen(const ap_uint<512> *, ap_uint<64> *, ap_uint<64> *, ap_uint<512> *, hls::stream<pkt> &,
                             hls::stream<order_pkt> &, unsigned long long, unsigned long long);

// small made-up series with some close-together ticks
static std::vector<TobTick> make_series(int n)
{
    std::vector<TobTick> s;
    uint64_t t = 1796913000038273072ull;
    uint32_t bid = 42978;
    for (int i = 0; i < n; i++)
    {
        t += (i % 7 == 0) ? 50 : 20000 + 3000 * (i % 5);
        if (i % 4 == 3)
            bid += (i % 8 == 3) ? 1 : -1;
        s.push_back({t, bid, 40u * (1 + i % 5), bid + 42, 40u * (1 + (i * 3) % 7)});
        if (i % 9 == 4)
        {
            s.back().ask_px = s[i - 1].ask_px;
            s.back().ask_sz = s[i - 1].ask_sz;
        }
    }
    return s;
}

static int run(const std::vector<TobTick> &series, int nstreams, uint64_t stagger, double ns_per_cycle)
{
    std::vector<MsgSlot> ev = quote_build_events(series, nstreams, stagger);
    add_stream_control(ev);
    const size_t n = ev.size();
    std::vector<ap_uint<512>> mem(2 * n, 0);
    for (size_t i = 0; i < n; i++)
        for (int b = 0; b < SLOT_BYTES; b++)
            mem[2 * i + b / 64].range(8 * (b % 64) + 7, 8 * (b % 64)) = ev[i].b[b];
    ap_uint<64> stats[3];
    std::vector<ap_uint<64>> sent(n, 0);
    const unsigned N_ORDERS = 6;
    std::vector<ap_uint<512>> log(MAX_ORDERS + 1, 0);
    hls::stream<pkt> out;
    hls::stream<order_pkt> orders_in;
    for (unsigned i = 0; i < N_ORDERS; i++)
    {
        order_pkt o;
        o.data = 0;
        o.data.range(7, 0) = ORDER_TYPE;
        o.data.range(63, 32) = i + 1;
        o.keep = -1;
        o.strb = -1;
        o.last = 1;
        orders_in.write(o);
    }
    krnl_tickgen(mem.data(), stats, sent.data(), log.data(), out, orders_in, n,
                 (unsigned long long)(ns_per_cycle * 65536));

    int err = 0;
    size_t k = 0, beats = 0, maxlen = 0, minlen = 999;
    while (!out.empty() && k < n + 10)
    {
        std::vector<uint8_t> dg;
        bool last = false;
        int nb = 0;
        while (!last && !out.empty())
        {
            pkt v = out.read();
            beats++;
            nb++;
            if (v.dest != 0)
            {
                if (err++ < 5)
                    printf("  bad dest\n");
            }
            int nbytes = 0;
            while (nbytes < 64 && v.keep[nbytes])
                nbytes++;
            for (int b = nbytes; b < 64; b++)
                if (v.keep[b])
                {
                    if (err++ < 5)
                        printf("  keep not contiguous\n");
                    break;
                }
            if (nbytes < 64 && !v.last)
            {
                if (err++ < 5)
                    printf("  partial beat without last\n");
            }
            for (int b = 0; b < nbytes; b++)
                dg.push_back(v.data.range(8 * b + 7, 8 * b));
            last = v.last;
        }
        if (k >= n)
        {
            k++;
            continue;
        }
        size_t len = ev[k].b[0];
        maxlen = std::max(maxlen, len);
        minlen = std::min(minlen, len);
        if (dg.size() != len || memcmp(dg.data(), ev[k].b, len))
        {
            if (err++ < 5)
                printf("  message %zu differs (%zu vs %zu bytes)\n", k, dg.size(), len);
        }
        if (nb != (len > 64 ? 2 : 1))
        {
            if (err++ < 5)
                printf("  message %zu: %d beats\n", k, nb);
        }
        k++;
    }
    if (k != n || !out.empty())
    {
        err++;
        printf("  got %zu of %zu messages\n", k, n);
    }
    if (stats[0] != n)
    {
        err++;
        printf("  stats mismatch\n");
    }
    for (size_t i = 0; i < n; i++)
    {
        uint64_t due = slot_send_ns(ev[i]), at = sent[i];
        if (at < due || at - due > (uint64_t)stats[1])
        {
            if (err++ < 5)
                printf("  sent_ns[%zu] = %llu, due %llu\n", i, (unsigned long long)at, (unsigned long long)due);
        }
    }
    if (log[0].range(63, 0) != N_ORDERS || log[0].range(127, 64) != 0 || log[0].range(191, 128) != 0)
    {
        err++;
        printf("  order_log totals %llu logged / %llu lost / %llu stale (exp %u / 0 / 0)\n",
               (unsigned long long)log[0].range(63, 0), (unsigned long long)log[0].range(127, 64),
               (unsigned long long)log[0].range(191, 128), N_ORDERS);
    }
    for (unsigned i = 0; i < N_ORDERS; i++)
        if (log[1 + i].range(63, 32) != i + 1 || log[1 + i].range(7, 0) != ORDER_TYPE)
        {
            if (err++ < 5)
                printf("  order_log[%u] wrong\n", 1 + i);
        }
    if (stats[1] > ns_per_cycle * (4 * 4 * nstreams + 8))
    {
        err++;
        printf("  max lateness %llu ns\n", (unsigned long long)stats[1]);
    }
    printf("  %d streams, stagger %llu: %zu quotes -> %zu messages (%zu-%zu bytes), %zu beats, max late %llu ns, mean "
           "%.1f ns -> %s\n",
           nstreams, (unsigned long long)stagger, series.size() * nstreams, n, minlen, maxlen, beats,
           (unsigned long long)stats[1], double((uint64_t)stats[2]) / n, err ? "FAIL" : "ok");
    return err;
}

int main(int argc, char **argv)
{
    int err = 0;
    if (argc > 1)
    {
        std::vector<TobTick> s = tob_first(tob_read_csv(argv[1]), 2000000000ull);
        err += run(s, 100, (uint64_t)(tob_mean_gap(s) / 100), 3.333);
    }
    std::vector<TobTick> series = make_series(60);
    err += run(series, 100, 0, 3.333);
    err += run(series, 100, 37, 3.333);
    err += run(series, 1, 0, 3.333);
    printf("%s (%d errors)\n", err ? "FAIL" : "PASS", err);
    return err != 0;
}
