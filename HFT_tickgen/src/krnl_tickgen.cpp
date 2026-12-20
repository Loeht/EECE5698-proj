#include "ap_axi_sdata.h"
#include "ap_int.h"
#include "hls_stream.h"
#include "../../HFT_kernel/src/mqttsn_tick.h"
#include "tickgen_params.h"

#define DWIDTH 512
#define TDWIDTH 16
typedef ap_axiu<DWIDTH, 1, 1, TDWIDTH> pkt;
typedef ap_uint<512> word;
typedef ap_axiu<256, 0, 0, 0> order_pkt;

// each message is two 512 bit words
static void reader(const word *events, ap_uint<64> n_msgs, hls::stream<word> &out)
{
    const ap_uint<64> n_words = n_msgs * 2;
read_loop:
    for (ap_uint<64> i = 0; i < n_words; i++)
    {
#pragma HLS PIPELINE II = 1
#pragma HLS LOOP_TRIPCOUNT min = 1 max = 1000000
        out.write(events[i]);
    }
}

static ap_uint<64> keep_bytes(ap_uint<7> n)
{
#pragma HLS INLINE
    return n >= 64 ? ~ap_uint<64>(0) : ap_uint<64>((ap_uint<65>(1) << n) - 1);
}

static void emit(hls::stream<pkt> &k2n, word data, ap_uint<64> keep, bool last)
{
#pragma HLS INLINE
    pkt v;
    v.data = data;
    v.keep = keep;
    v.strb = keep;
    v.user = 0;
    v.id = 0;
    v.dest = 0;
    v.last = last;
    k2n.write(v);
}

static void pacer(hls::stream<word> &in, hls::stream<pkt> &k2n, hls::stream<ap_uint<64>> &sent_fifo,
                  hls::stream<ap_uint<1>> &started, hls::stream<ap_uint<1>> &done, ap_uint<64> n_msgs,
                  ap_uint<64> ns_per_cycle_q16, ap_uint<64> *stats)
{
    ap_uint<80> now_q = 0; // ns in Q16
    word w0 = 0, w1 = 0;
    bool h0 = false, h1 = false;
    bool second = false;
    ap_uint<64> sent = 0, max_late = 0, sum_late = 0;

pace_loop:
    while (sent < n_msgs || second)
    {
#pragma HLS PIPELINE II = 1
#pragma HLS LOOP_TRIPCOUNT min = 1 max = 1000000
        now_q += ns_per_cycle_q16;
        ap_uint<64> now = now_q >> 16;
        ap_uint<8> len = w0.range(7, 0);

        // wait for the scheduled time, then send one or two beats
        if (second)
        {
            emit(k2n, w1, keep_bytes(len - 64), true);
            sent++;
            second = false;
            h0 = false;
            h1 = false;
        }
        else if (!h0)
        {
            if (!in.empty())
            {
                w0 = in.read();
                h0 = true;
            }
        }
        else if (!h1)
        {
            if (!in.empty())
            {
                w1 = in.read();
                h1 = true;
            }
        }
        else
        {
            ap_uint<64> ts = w1.range(511, 448);
            if (now >= ts)
            {
                ap_uint<64> late = now - ts;
                sum_late += late;
                if (late > max_late)
                    max_late = late;
                sent_fifo.write(now);
                if (sent == 0)
                    started.write(1);
                if (len > 64)
                {
                    emit(k2n, w0, ~ap_uint<64>(0), false);
                    second = true;
                }
                else
                {
                    emit(k2n, w0, keep_bytes(len), true);
                    sent++;
                    h0 = false;
                    h1 = false;
                }
            }
        }
    }

    done.write(1);
    stats[0] = sent;
    stats[1] = max_late;
    stats[2] = sum_late;
}

static void sent_writer(hls::stream<ap_uint<64>> &sent_fifo, ap_uint<64> *sent_ns, ap_uint<64> n_msgs)
{
sent_loop:
    for (ap_uint<64> i = 0; i < n_msgs; i++)
    {
#pragma HLS PIPELINE II = 1
#pragma HLS LOOP_TRIPCOUNT min = 1 max = 1000000
        sent_ns[i] = sent_fifo.read();
    }
}

static void order_logger(hls::stream<order_pkt> &orders_in, hls::stream<ap_uint<1>> &started,
                         hls::stream<ap_uint<1>> &done, hls::stream<word> &records)
{
    // count clocks instead of ns here, the host converts
    ap_uint<64> clock = 0;
    ap_uint<64> listen_left = LISTEN_CYCLES;
    bool is_started = false, is_done = false;
    ap_uint<64> logged = 0, lost = 0, stale = 0;
log_loop:
    for (;;)
    {
#pragma HLS PIPELINE II = 1
#pragma HLS LOOP_TRIPCOUNT min = 1 max = 1000000
        clock++;
        ap_uint<1> start_token;
        if (!is_started && started.read_nb(start_token))
            is_started = true;
        ap_uint<1> done_token;
        if (!is_done && done.read_nb(done_token))
            is_done = true;
        else if (is_done && listen_left != 0)
            listen_left--;
        order_pkt in;
        if (orders_in.read_nb(in))
        {
            if (!is_started)
            {
                stale++;
            }
            else if (records.full())
            {
                lost++;
            }
            else
            {
                word r = 0;
                r.range(255, 0) = in.data;
                r.range(319, 256) = clock;
                records.write(r);
                logged++;
            }
        }
        if (is_done && listen_left == 0)
            break;
    }
    // bit 511 marks the totals record
    word end = 0;
    end[511] = 1;
    end.range(63, 0) = logged;
    end.range(127, 64) = lost;
    end.range(191, 128) = stale;
    records.write(end);
}

static void record_writer(hls::stream<word> &records, word *order_log)
{
    ap_uint<64> n = 0;
    word end = 0;
record_loop:
    for (;;)
    {
#pragma HLS PIPELINE II = 1
#pragma HLS LOOP_TRIPCOUNT min = 1 max = 100000
        word r = records.read();
        if (r[511])
        {
            end = r;
            break;
        }
        if (n < MAX_ORDERS)
            order_log[1 + n] = r;
        n++;
    }
    end[511] = 0;
    order_log[0] = end; // totals go first, records after
}

extern "C"
{
void krnl_tickgen(const word *events, ap_uint<64> *stats, ap_uint<64> *sent_ns, word *order_log, hls::stream<pkt> &k2n,
                  hls::stream<order_pkt> &orders_in, unsigned long long n_msgs, unsigned long long ns_per_cycle_q16)
{
#pragma HLS INTERFACE m_axi port = events offset = slave bundle = gmem0 max_read_burst_length =                        \
    64 num_read_outstanding = 16 depth = 1024
#pragma HLS INTERFACE m_axi port = stats offset = slave bundle = gmem1 depth = 3
#pragma HLS INTERFACE m_axi port = sent_ns offset = slave bundle = gmem2 max_write_burst_length = 64 depth = 1024
#pragma HLS INTERFACE m_axi port = order_log offset = slave bundle = gmem3 depth = 1024
#pragma HLS INTERFACE axis port = k2n
#pragma HLS INTERFACE axis port = orders_in
#pragma HLS INTERFACE s_axilite port = events bundle = control
#pragma HLS INTERFACE s_axilite port = stats bundle = control
#pragma HLS INTERFACE s_axilite port = sent_ns bundle = control
#pragma HLS INTERFACE s_axilite port = order_log bundle = control
#pragma HLS INTERFACE s_axilite port = n_msgs bundle = control
#pragma HLS INTERFACE s_axilite port = ns_per_cycle_q16 bundle = control
#pragma HLS INTERFACE s_axilite port = return bundle = control
#pragma HLS DATAFLOW

    hls::stream<word, 512> fifo;
    hls::stream<ap_uint<64>, 1024> sent_fifo;
    hls::stream<ap_uint<1>, 2> started;
    hls::stream<ap_uint<1>, 2> done;
    hls::stream<word, 1024> records;
    reader(events, n_msgs, fifo);
    pacer(fifo, k2n, sent_fifo, started, done, n_msgs, ns_per_cycle_q16, stats);
    sent_writer(sent_fifo, sent_ns, n_msgs);
    order_logger(orders_in, started, done, records);
    record_writer(records, order_log);
}
}
