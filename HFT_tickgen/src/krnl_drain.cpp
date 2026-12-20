// Eats everything coming in from the network and passes single beat orders ('O') to krnl_tickgen.
#include "ap_axi_sdata.h"
#include "ap_int.h"
#include "hls_stream.h"
#include "../../HFT_kernel/src/mqttsn_tick.h"

typedef ap_axiu<512, 1, 1, 16> pkt;
typedef ap_axiu<256, 0, 0, 0> order_pkt;

extern "C"
{
void krnl_drain(hls::stream<pkt> &n2k, hls::stream<order_pkt> &orders)
{
#pragma HLS INTERFACE axis port = n2k
#pragma HLS INTERFACE axis port = orders
#pragma HLS INTERFACE ap_ctrl_none port = return
#pragma HLS PIPELINE II = 1 style = flp
    static bool in_datagram = false;
    if (!n2k.empty())
    {
        pkt in = n2k.read();
        if (!in_datagram && in.last && in.data.range(7, 0) == ORDER_TYPE)
        {
            order_pkt out;
            out.data = in.data.range(255, 0);
            out.keep = -1;
            out.strb = -1;
            out.last = 1;
            if (!orders.full())
                orders.write(out); // never stall the network
        }
        in_datagram = !in.last;
    }
}
}
