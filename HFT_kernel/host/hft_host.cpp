// Host for the HFT card: sets up the network layer and krnl_hft, then waits for the
// tick generator's start / end of stream and prints the results.
#include <array>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <string>
#include <thread>
#include <vnx/cmac.hpp>
#include <vnx/networklayer.hpp>
#include <experimental/xrt_ip.h>
#include <xrt/xrt_device.h>

// krnl_hft register map (see the HLS report)
enum : uint32_t
{
    REG_RUN_ID = 0x10,
    REG_RECEIVED_COUNT = 0x18,
    REG_ORDER_COUNT = 0x28,
    REG_DROPPED_COUNT = 0x38,
    REG_STREAM_STATUS = 0x48,
    REG_IGNORED_COUNT = 0x58
};

static volatile sig_atomic_t g_stop = 0;

static void on_sigint(int)
{
    g_stop = 1;
}

// all the result registers, to tell when the kernel has seen this run's first datagram
static std::array<uint32_t, 5> read_state(xrt::ip &kernel)
{
    return {kernel.read_register(REG_STREAM_STATUS), kernel.read_register(REG_RECEIVED_COUNT),
            kernel.read_register(REG_ORDER_COUNT), kernel.read_register(REG_DROPPED_COUNT),
            kernel.read_register(REG_IGNORED_COUNT)};
}

int main(int argc, char **argv)
{
    const char *usage_text = "usage: %s <xclbin> --peer-ip IP [--my-ip 10.1.212.102]\n";
    if (argc < 2 || argv[1][0] == '-')
    {
        fprintf(stderr, usage_text, argv[0]);
        return 1;
    }
    const std::string xclbin = argv[1];
    std::string my_ip = "10.1.212.102";
    std::string peer_ip;
    const int port = 62781;
    const int device_id = 0;
    const int rs_fec = 0;
    for (int i = 2; i < argc; i++)
    {
        std::string option = argv[i];
        if (i + 1 >= argc)
        {
            fprintf(stderr, "option %s needs a value\n", option.c_str());
            return 1;
        }
        std::string value = argv[++i];
        if (option == "--my-ip")
            my_ip = value;
        else if (option == "--peer-ip")
            peer_ip = value;
        else
        {
            fprintf(stderr, "unknown option %s\n", option.c_str());
            fprintf(stderr, usage_text, argv[0]);
            return 1;
        }
    }
    if (peer_ip.empty())
    {
        fprintf(stderr, usage_text, argv[0]);
        return 1;
    }

    xrt::device device(device_id);
    auto uuid = device.load_xclbin(xclbin);
    std::this_thread::sleep_for(std::chrono::seconds(1));

    auto cmac = vnx::CMAC(xrt::ip(device, uuid, "cmac_0:{cmac_0}"));
    cmac.set_rs_fec(rs_fec);
    bool link_up = false;
    for (int attempt = 0; attempt < 10 && !link_up; attempt++)
    {
        link_up = cmac.link_status()["rx_status"];
        if (!link_up)
            std::this_thread::sleep_for(std::chrono::seconds(1));
    }
    if (!link_up)
    {
        printf("link DOWN\n");
        return 1;
    }

    auto network_layer = vnx::Networklayer(xrt::ip(device, uuid, "networklayer:{networklayer_0}"));
    network_layer.update_ip_address(my_ip);
    network_layer.configure_socket(0, peer_ip, port, port, true);
    network_layer.populate_socket_table();

    auto kernel = xrt::ip(device, uuid, "krnl_hft:{krnl_hft_0}");
    // a new run id makes the kernel reset its state on the first datagram
    uint32_t run_id = kernel.read_register(REG_RUN_ID) + 1;
    if (run_id == 0)
        run_id = 1;
    kernel.write_register(REG_RUN_ID, run_id);
    printf("hft_host: run %u, %s and %s, port %d\n", run_id, my_ip.c_str(), peer_ip.c_str(), port);

    signal(SIGINT, on_sigint);
    // registers only update when a datagram comes in, so ignore them until they change
    const std::array<uint32_t, 5> stale_state = read_state(kernel);
    bool fresh = false;
    printf("waiting for the start of stream\n");
    fflush(stdout);
    typedef std::chrono::steady_clock clock_type;
    bool arp_done = false;
    uint32_t last_status = 0;
    clock_type::time_point start_time{}, end_time{};
    auto next_arp = clock_type::now();
    while (!g_stop)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        auto now = clock_type::now();
        // keep trying ARP until the tick generator answers
        if (!arp_done && now >= next_arp)
        {
            network_layer.arp_discovery();
            for (auto &entry : network_layer.read_arp_table(255))
                if (entry.second.second == peer_ip)
                    arp_done = true;
            next_arp = now + std::chrono::seconds(1);
        }
        if (!fresh)
            fresh = read_state(kernel) != stale_state;
        uint32_t status = fresh ? kernel.read_register(REG_STREAM_STATUS) : 0;
        if (status != last_status)
        {
            if (status >= 1 && last_status == 0)
            {
                start_time = now;
                printf("start of stream\n");
            }
            if (status == 2)
            {
                end_time = now;
                printf("end of stream\n");
            }
            fflush(stdout);
            last_status = status;
            if (status == 2)
                break;
        }
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    if (!fresh)
    {
        printf("\nhft_host: stopped, nothing received\n");
        return 0;
    }
    uint32_t received = kernel.read_register(REG_RECEIVED_COUNT);
    uint32_t orders = kernel.read_register(REG_ORDER_COUNT);
    uint32_t dropped = kernel.read_register(REG_DROPPED_COUNT);
    uint32_t ignored = kernel.read_register(REG_IGNORED_COUNT);
    printf("hft_host: %u quotes, %u orders, %u dropped, %u ignored\n", received, orders, dropped, ignored);
    if (last_status == 2)
    {
        double seconds = std::chrono::duration<double>(end_time - start_time).count();
        printf("  time: %.3f s\n", seconds);
        printf("  throughput: %.0f quotes/s, %.0f orders/s\n", received / seconds, orders / seconds);
    }
    else
    {
        printf("  stopped before the end of stream\n");
    }
    return 0;
}
