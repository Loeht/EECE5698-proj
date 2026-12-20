#pragma once
// Tick generator settings, shared by krnl_tickgen, tickgen_host and the testbench.
// Changing one means rebuilding the xclbin.
#define CLOCK_MHZ 300
#define MAX_ORDERS 262143
#define LISTEN_CYCLES 30000000 // keep logging orders for 100 ms after the last quote
