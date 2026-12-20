#pragma once

// Strategy settings, shared by the kernel, the CPU version and the testbench.
// Changing one means rebuilding the xclbin.
#define THRESHOLD_CENTS 2 // trade when mid is this far from the ALMA
#define MIN_IMBALANCE_PERCENT 20 // book must lean at least this much the same way
#define MAX_POSITION 500 // shares, long or short
#define ORDER_QUANTITY 100 // shares per order
#define COOLDOWN_QUOTES 10 // quotes to skip on a stream after it trades
#define TRANSMIT_SOCKET 0 // network layer socket entry orders are sent to
