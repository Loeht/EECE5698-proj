// C sim testbench for krnl_hft. Feeds the real CSV through the kernel twice (two run ids)
// and checks every order against a plain C++ reference model.
#include <cstdio>
#include <cmath>
#include <cstring>
#include <deque>
#include <vector>
#include "ap_axi_sdata.h"
#include "ap_int.h"
#include "hls_stream.h"
#include "../../HFT_tickgen/host/tob_events.hpp"
#include "../src/alma_weights.h"
#include "../src/strategy_params.h"

typedef ap_axiu<512, 1, 1, 16> pkt;
extern "C" void krnl_hft(hls::stream<pkt> &, hls::stream<pkt> &, unsigned, unsigned *, unsigned *, unsigned *,
                         unsigned *, unsigned *);
static const int EXTRA_QUOTES = 5;

static const int NSTREAMS = 10, TX_DEST = TRANSMIT_SOCKET;
static const int THRESH = THRESHOLD_CENTS, IMB = MIN_IMBALANCE_PERCENT, MAX_POS = MAX_POSITION, QTY = ORDER_QUANTITY,
                 COOLDOWN = COOLDOWN_QUOTES;

// reference model state for one stream
struct Ref
{
    bool hb = false, ha = false;
    uint32_t bid = 0, bsz = 0, ask = 0, asz = 0;
    std::deque<long long> h;
    int pos = 0, cool = 0;
};

static std::vector<long long> alma_weights(int n)
{
    double m = ALMA_OFFSET * (n - 1), s = n / ALMA_SIGMA, total = 0;
    std::vector<double> w(n);
    for (int i = 0; i < n; i++)
    {
        w[i] = std::exp(-(i - m) * (i - m) / (2 * s * s));
        total += w[i];
    }
    std::vector<long long> q(n);
    long long sum = 0;
    int big = 0;
    for (int i = 0; i < n; i++)
    {
        q[i] = std::llround(w[i] / total * ALMA_SCALE);
        sum += q[i];
        if (q[i] > q[big])
            big = i;
    }
    q[big] += ALMA_SCALE - sum;
    return q;
}
static const std::vector<long long> W_ALMA = alma_weights(ALMA_WINDOW);

static long long alma_scaled(const std::deque<long long> &h, const std::vector<long long> &w)
{
    long long acc = 0;
    size_t n = w.size(), first = h.size() - n;
    for (size_t i = 0; i < n; i++)
        acc += w[i] * h[first + i];
    return acc;
}

static int ref_strategy(Ref &r, const QuoteInfo &q, uint32_t &price)
{
    r.bid = q.bid_px;
    r.bsz = q.bid_sz;
    r.hb = true;
    r.ask = q.ask_px;
    r.asz = q.ask_sz;
    r.ha = true;
    if (!r.hb || !r.ha)
        return 0;
    long long mid2 = (long long)r.bid + r.ask;
    r.h.push_back(mid2);
    if ((int)r.h.size() > ALMA_WINDOW)
        r.h.pop_front();
    if (r.cool > 0)
    {
        r.cool--;
        return 0;
    }
    if ((int)r.h.size() < ALMA_WINDOW || r.ask <= r.bid)
        return 0;
    long long dev = mid2 * ALMA_SCALE - alma_scaled(r.h, W_ALMA), lim = 2LL * THRESH * ALMA_SCALE;
    if ((long long)r.bsz + r.asz == 0)
        return 0;
    long long imb = ((long long)r.bsz - r.asz) * 100 / ((long long)r.bsz + r.asz);
    int side = 0;
    if (dev < -lim && imb >= IMB && r.pos + QTY <= MAX_POS)
        side = 1;
    else if (dev > lim && imb <= -IMB && r.pos - QTY >= -MAX_POS)
        side = 2;
    if (!side)
        return 0;
    r.pos += side == 1 ? QTY : -QTY;
    r.cool = COOLDOWN;
    price = side == 1 ? r.ask : r.bid;
    return side;
}

static void send_datagram(hls::stream<pkt> &in, const uint8_t *m, size_t len)
{
    for (size_t off = 0; off < len; off += 64)
    {
        pkt v;
        v.data = 0;
        v.keep = 0;
        for (size_t b = 0; b < 64 && off + b < len; b++)
        {
            v.data.range(8 * b + 7, 8 * b) = m[off + b];
            v.keep[b] = 1;
        }
        v.strb = v.keep;
        v.last = off + 64 >= len;
        v.dest = 0;
        v.user = 0;
        v.id = 0;
        in.write(v);
    }
}

// kernel streams and result registers for one run
struct KernelIO
{
    hls::stream<pkt> in, out;
    unsigned run_id = 0, rx = 0, nord = 0, bad = 0, status = 99, ignored = 0;
};

static void call_kernel(KernelIO &io)
{
    krnl_hft(io.in, io.out, io.run_id, &io.rx, &io.nord, &io.bad, &io.status, &io.ignored);
}

// quotes outside CONNECT..DISCONNECT, which the kernel must ignore
static void send_extra(KernelIO &io, const std::vector<MsgSlot> &ev)
{
    for (int i = 0; i < EXTRA_QUOTES; i++)
    {
        send_datagram(io.in, ev[i].b, ev[i].b[0]);
        call_kernel(io);
    }
}

int main(int argc, char **argv)
{
    int weight_errors = 0;
    printf("ALMA weights (window %d, offset %g, sigma %g, sum %d):", ALMA_WINDOW, ALMA_OFFSET, ALMA_SIGMA, ALMA_SCALE);
    for (int i = 0; i < ALMA_WINDOW; i++)
    {
        printf(" %lld", W_ALMA[i]);
        if (W_ALMA[i] != ALMA_WEIGHTS[i])
            weight_errors++;
    }
    printf("%s\n", weight_errors ? "  <- MISMATCH with src/alma_weights.h, rerun tools/alma_weights.py" : "");
    const char *path = argc > 1 ? argv[1] : "AMD_sip_2026-12-10_0930-0945.csv";
    std::vector<TobTick> series = tob_first(tob_read_csv(path), 60000000000ull);
    std::vector<QuoteInfo> info;
    std::vector<MsgSlot> ev = quote_build_events(series, NSTREAMS, (uint64_t)(tob_mean_gap(series) / NSTREAMS), &info);

    std::vector<std::vector<uint8_t>> want;
    std::vector<Ref> ref(NSTREAMS);
    uint32_t oid = 1;
    for (const QuoteInfo &t : info)
    {
        uint32_t price;
        int side = ref_strategy(ref[t.stream], t, price);
        if (!side)
            continue;
        std::vector<uint8_t> o(32, 0);
        int32_t pos = ref[t.stream].pos;
        uint32_t qty = QTY, seq = t.msg_id;
        uint16_t s = t.stream;
        o[0] = ORDER_TYPE;
        o[1] = side;
        memcpy(&o[2], &s, 2);
        memcpy(&o[4], &oid, 4);
        oid++;
        memcpy(&o[8], &t.ts_ns, 8);
        memcpy(&o[16], &price, 4);
        memcpy(&o[20], &qty, 4);
        memcpy(&o[24], &seq, 4);
        memcpy(&o[28], &pos, 4);
        want.push_back(o);
    }

    int err = weight_errors;
    for (unsigned run_id = 1; run_id <= 2; run_id++)
    {
        KernelIO io;
        io.run_id = run_id;
        hls::stream<pkt> &in = io.in, &out = io.out;
        unsigned &rx = io.rx, &nord = io.nord, &bad = io.bad, &status = io.status, &ignored = io.ignored;
        unsigned bad_sent = 0;
        send_extra(io, ev);
        if (status != 0)
        {
            err++;
            printf("run %u: stream_status %u before the CONNECT (exp 0)\n", run_id, status);
        }
        std::vector<uint8_t> control = mqttsn_connect();
        send_datagram(in, control.data(), control.size());
        call_kernel(io);
        if (status != 1)
        {
            err++;
            printf("run %u: stream_status %u after the CONNECT (exp 1)\n", run_id, status);
        }
        for (size_t i = 0; i < ev.size(); i++)
        {
            const uint8_t *m = ev[i].b;
            size_t len = m[0];
            if (i % 1000 == 500)
            {
                std::vector<uint8_t> broken(m, m + len);
                switch (bad_sent % 3)
                {
                case 0:
                    broken[1] = 0x0D;
                    break;
                case 1:
                    broken.resize(len - 5);
                    break;
                case 2:
                    broken[4] = 0;
                    broken[3] = 0;
                    break;
                }
                send_datagram(in, broken.data(), broken.size());
                call_kernel(io);
                bad_sent++;
            }
            send_datagram(in, m, len);
            call_kernel(io);
        }
        control = mqttsn_disconnect();
        send_datagram(in, control.data(), control.size());
        call_kernel(io);
        if (status != 2)
        {
            err++;
            printf("run %u: stream_status %u after the DISCONNECT (exp 2)\n", run_id, status);
        }
        send_extra(io, ev);
        if (status != 2 || ignored != 2 * EXTRA_QUOTES)
        {
            err++;
            printf("run %u: stream_status %u (exp 2), ignored %u (exp %d)\n", run_id, status, ignored,
                   2 * EXTRA_QUOTES);
        }
        FILE *trades = run_id == 1 ? fopen("csim_trades.csv", "w") : nullptr;
        if (trades)
            fprintf(trades, TRADES_CSV_COLUMNS);

        int run_err = 0;
        size_t k = 0;
        while (!out.empty())
        {
            pkt v = out.read();
            if (v.keep != ap_uint<64>(0xFFFFFFFFull) || !v.last || v.dest != TX_DEST)
            {
                if (run_err++ < 5)
                    printf("bad framing, order %zu\n", k);
            }
            uint8_t o[32];
            for (int b = 0; b < 32; b++)
                o[b] = v.data.range(8 * b + 7, 8 * b);
            if (k >= want.size() || memcmp(o, want[k].data(), ORDER_BYTES))
            {
                if (run_err++ < 5)
                {
                    printf("run %u order %zu differs:\n  got ", run_id, k);
                    for (int b = 0; b < 32; b++)
                        printf("%02x", o[b]);
                    if (k < want.size())
                    {
                        printf("\n  exp ");
                        for (int b = 0; b < 32; b++)
                            printf("%02x", want[k][b]);
                    }
                    printf("\n");
                }
            }
            if (trades)
                trades_csv_row(trades, order_decode(o));
            k++;
        }
        if (trades)
            fclose(trades);
        if (k != want.size())
        {
            run_err++;
            printf("run %u: got %zu orders, expected %zu\n", run_id, k, want.size());
        }
        if (rx != ev.size() || nord != k || bad != bad_sent)
        {
            run_err++;
            printf("run %u counters: quotes %u (exp %zu), orders %u (exp %zu), bad %u (exp %u)\n", run_id, rx,
                   ev.size(), nord, k, bad, bad_sent);
        }

        printf("run %u: %zu quotes, %u malformed dropped, %u ignored, %zu orders, %s\n", run_id, ev.size(), bad,
               ignored, k, run_err ? "MISMATCH" : "match the reference");
        err += run_err;
    }
    printf("%s (%d errors)\n", err ? "FAIL" : "PASS", err);
    return err != 0;
}
