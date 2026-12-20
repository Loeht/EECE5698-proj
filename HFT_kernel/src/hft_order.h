#pragma once
#include "ap_int.h"
#include "mqttsn_tick.h"

// order sent back to the tick generator, packed into one 256 bit word
struct hft_order
{
    ap_uint<8> type;
    ap_uint<8> side;
    ap_uint<16> stream;
    ap_uint<32> order_id;
    ap_uint<64> ts_ns;
    ap_uint<32> price;
    ap_uint<32> quantity;
    ap_uint<32> quote_sequence;
    ap_int<32> position;
};

static inline ap_uint<256> order_pack(const hft_order &order)
{
    ap_uint<256> word;
    word.range(7, 0) = order.type;
    word.range(15, 8) = order.side;
    word.range(31, 16) = order.stream;
    word.range(63, 32) = order.order_id;
    word.range(127, 64) = order.ts_ns;
    word.range(159, 128) = order.price;
    word.range(191, 160) = order.quantity;
    word.range(223, 192) = order.quote_sequence;
    word.range(255, 224) = ap_uint<32>(order.position);
    return word;
}
