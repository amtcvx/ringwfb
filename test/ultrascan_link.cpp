/*
Compilation :
g++ -std=c++20 -O3 -march=native -flto ultrascan_link.cpp -I../devourer/src -L../devourer/build -ldevourer -lusb-1.0 -lpthread -o ultrascan_link

./ultrascan_link slave

gst-launch-1.0 -e udpsrc port=5601 caps="application/x-rtp,media=video,clock-rate=90000,encoding-name=H265,payload=96" ! \
  rtpjitterbuffer latency=25 drop-on-latency=true ! \
  rtph265depay ! h265parse ! avdec_h265 ! autovideosink sync=false


./ultrascan_link master

gst-launch-1.0 v4l2src device=/dev/video0 ! \
  video/x-raw,format=YUY2,width=640,height=480,framerate=30/1 ! \
  videoconvert ! video/x-raw,format=I420 ! \

gst-launch-1.0 -e videotestsrc is-live=true pattern=ball ! \
  video/x-raw,width=1280,height=720,framerate=30/1,format=I420 ! \

  x265enc tune=zerolatency speed-preset=ultrafast bitrate=3000 key-int-max=15 option-string="repeat-headers=1" ! \
  rtph265pay config-interval=-1 pt=96 mtu=1350 ! \
  udpsink host=127.0.0.1 port=5600 sync=false

*/

#include <iostream>
#include <string_view>
#include <array>
#include <deque>
#include <cstring>
#include <memory>
#include <chrono>
#include <thread>
#include <atomic>
#include <csignal>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <libusb-1.0/libusb.h>

#include "WiFiDriver.h"
#include "DeviceConfig.h"
#include "IRadio.h"
#include "RxPacket.h"

using namespace std::chrono_literals;

constexpr uint8_t  FIXED_CHANNEL   = 140;
constexpr uint16_t UDP_TX_IN_PORT  = 5600; // GStreamer TX -> Master
constexpr uint16_t UDP_RX_OUT_PORT = 5601; // Slave -> GStreamer RX
constexpr uint8_t  LINK_MAC[6]     = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};

#pragma pack(push, 1)
struct RadiotapHeader {
    uint8_t  it_version = 0;
    uint8_t  it_pad = 0;
    uint16_t it_len = 13;
    uint32_t it_present = 0x00008000; // IEEE80211_RADIOTAP_TX_FLAGS
    uint8_t  rate_or_pad = 0;
    uint16_t tx_flags = 0x0008;       // IEEE80211_RADIOTAP_F_TX_NOACK
    uint16_t pad2 = 0;
};

struct Ieee80211Header {
    uint16_t frame_control = 0x0008;  // Data frame
    uint16_t duration = 0;
    uint8_t  addr1[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF}; // Broadcast
    uint8_t  addr2[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55}; // Source MAC (Master)
    uint8_t  addr3[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55}; // BSSID
    uint16_t seq_ctrl = 0;
};
#pragma pack(pop)

struct DelayedPacket {
    std::chrono::steady_clock::time_point send_at;
    size_t len;
    std::array<uint8_t, 1600> data;
};

struct UsbSession {
    libusb_context* ctx = nullptr;
    libusb_device_handle* handle = nullptr;
    bool claimed = false;
    bool kernel_detached = false;

    ~UsbSession() {
        if (handle) {
            if (claimed) libusb_release_interface(handle, 0);
            if (kernel_detached) libusb_attach_kernel_driver(handle, 0);
            libusb_close(handle);
        }
        if (ctx) libusb_exit(ctx);
    }
};

static std::atomic<bool> g_running{true};
void handle_sigint(int) { g_running.store(false, std::memory_order_relaxed); }

int run_master(std::unique_ptr<IRadio>& dev) {
    dev->InitWrite(SelectedChannel{FIXED_CHANNEL, 0, CHANNEL_WIDTH_20});
    dev->SetCcaMode(true);

    devourer::TxMode tx_mode{};
    tx_mode.mode = devourer::TxMode::Mode::HT;
    tx_mode.ht_mcs = 3;
    tx_mode.bw_mhz = 20;
    tx_mode.sgi = true;
    tx_mode.ldpc = true;
    tx_mode.stbc = true;
    dev->SetTxMode(tx_mode);

    int udp_fd = socket(AF_INET, SOCK_DGRAM, 0);
    int rcvbuf = 1024 * 1024;
    setsockopt(udp_fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(UDP_TX_IN_PORT);
    if (bind(udp_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        std::cerr << "[MASTER] Erreur bind UDP port " << UDP_TX_IN_PORT << "\n";
        close(udp_fd);
        return 1;
    }
    timeval tv{0, 1000};
    setsockopt(udp_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    std::atomic<uint64_t> tx_packets{0}, tx_bytes{0};

    std::thread tx_thread([&]() {
        std::array<uint8_t, 1600> frame_buf{};
        std::deque<DelayedPacket> retry_queue;
        RadiotapHeader rtap{};
        Ieee80211Header dot11{};
        uint16_t seq_num = 0;

        constexpr size_t hdr_size = sizeof(RadiotapHeader) + sizeof(Ieee80211Header);
        std::memcpy(frame_buf.data(), &rtap, sizeof(RadiotapHeader));

        while (g_running.load(std::memory_order_relaxed)) {
            auto now = std::chrono::steady_clock::now();

            while (!retry_queue.empty() && retry_queue.front().send_at <= now) {
                auto& item = retry_queue.front();
                dot11.seq_ctrl = (seq_num++ & 0x0FFF) << 4;
                std::memcpy(item.data.data() + sizeof(RadiotapHeader), &dot11, sizeof(Ieee80211Header));
                if (dev->send_packet(item.data.data(), item.len)) tx_packets++;
                retry_queue.pop_front();
            }

            ssize_t n = recv(udp_fd, frame_buf.data() + hdr_size, frame_buf.size() - hdr_size, 0);
            if (n <= 0) continue;

            const size_t total_len = hdr_size + static_cast<size_t>(n);
            dot11.seq_ctrl = (seq_num++ & 0x0FFF) << 4;
            std::memcpy(frame_buf.data() + sizeof(RadiotapHeader), &dot11, sizeof(Ieee80211Header));

            if (dev->send_packet(frame_buf.data(), total_len)) {
                tx_packets++;
                tx_bytes += static_cast<uint64_t>(n);
            }

            if (retry_queue.size() < 256) {
                DelayedPacket dp{std::chrono::steady_clock::now() + 8ms, total_len, {}};
                std::memcpy(dp.data.data(), frame_buf.data(), total_len);
                retry_queue.push_back(std::move(dp));
            }
        }
    });

    std::cout << "[MASTER - TX] Canal " << static_cast<int>(FIXED_CHANNEL)
              << " | Ecoute UDP :" << UDP_TX_IN_PORT << "\n";

    while (g_running.load(std::memory_order_relaxed)) {
        std::this_thread::sleep_for(1s);
        if (!g_running.load(std::memory_order_relaxed)) break;
        std::cout << "[MASTER CH" << static_cast<int>(FIXED_CHANNEL) << "] "
                  << "TX: " << tx_packets.exchange(0) << " pkt/s | "
                  << (tx_bytes.exchange(0) * 8) / 1000 << " kbps\n";
    }

    if (tx_thread.joinable()) tx_thread.join();
    close(udp_fd);
    return 0;
}
int run_slave(std::unique_ptr<IRadio>& dev) {
    int udp_fd = socket(AF_INET, SOCK_DGRAM, 0);
    sockaddr_in dest_addr{};
    dest_addr.sin_family = AF_INET;
    dest_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    dest_addr.sin_port = htons(UDP_RX_OUT_PORT);

    std::atomic<uint64_t> rx_packets{0}, rx_bytes{0}, rx_dups{0};
    std::array<bool, 65536> rtp_seen{};
    bool first_rtp_pkt = true;

    auto on_rx_packet = [&](const Packet& pkt) {
        const uint8_t* data = pkt.Data.data();
        size_t len = pkt.Data.size();

        // Retirer les 4 octets de FCS (CRC32) ajoutés par le matériel Realtek
        if (pkt.RxAtrib.fcs_present && len >= 4) {
            len -= 4;
        }

        if (len <= sizeof(Ieee80211Header) + 12) return;

        const auto* dot11 = reinterpret_cast<const Ieee80211Header*>(data);
        if (std::memcmp(dot11->addr2, LINK_MAC, 6) != 0) return;

        const uint8_t* payload = data + sizeof(Ieee80211Header);
        const size_t payload_len = len - sizeof(Ieee80211Header);
        uint16_t rtp_seq = (static_cast<uint16_t>(payload[2]) << 8) | payload[3];

        if (first_rtp_pkt) {
            first_rtp_pkt = false;
        } else {
            if (rtp_seen[rtp_seq]) {
                rx_dups++;
                return;
            }
            rtp_seen[static_cast<uint16_t>(rtp_seq + 32768)] = false;
        }
        rtp_seen[rtp_seq] = true;

        ssize_t sent = sendto(udp_fd, payload, payload_len, 0,
                              reinterpret_cast<const sockaddr*>(&dest_addr), sizeof(dest_addr));
        if (sent > 0) {
            rx_packets++;
            rx_bytes += static_cast<uint64_t>(sent);
        }
    };

    std::thread rx_thread([&]() {
        dev->Init(on_rx_packet, SelectedChannel{FIXED_CHANNEL, 0, CHANNEL_WIDTH_20});
    });

    std::cout << "[SLAVE - RX] Canal " << static_cast<int>(FIXED_CHANNEL)
              << " | Sortie UDP :" << UDP_RX_OUT_PORT << "\n";

    while (g_running.load(std::memory_order_relaxed)) {
        std::this_thread::sleep_for(1s);
        if (!g_running.load(std::memory_order_relaxed)) break;
        std::cout << "[SLAVE CH" << static_cast<int>(FIXED_CHANNEL) << "] "
                  << "RX: " << rx_packets.exchange(0) << " pkt/s | "
                  << (rx_bytes.exchange(0) * 8) / 1000 << " kbps | "
                  << "Doublons: " << rx_dups.exchange(0) << "\n";
    }

    dev->StopRxLoop();
    if (rx_thread.joinable()) rx_thread.join();
    dev->Stop();
    close(udp_fd);
    return 0;
}

int main(int argc, char* argv[]) {
    if (argc != 2 || (std::string_view(argv[1]) != "master" && std::string_view(argv[1]) != "slave")) {
        std::cerr << "Usage : " << argv[0] << " <master|slave>\n";
        return 1;
    }
    const bool is_master = (std::string_view(argv[1]) == "master");

    std::signal(SIGINT, handle_sigint);
    std::signal(SIGTERM, handle_sigint);

    UsbSession usb;
    if (libusb_init(&usb.ctx) < 0) return 1;

    usb.handle = libusb_open_device_with_vid_pid(usb.ctx, 0x0b05, 0x17d2);
    if (!usb.handle) {
        std::cerr << "Adaptateur 0b05:17d2 introuvable\n";
        return 1;
    }

    if (libusb_kernel_driver_active(usb.handle, 0) == 1) {
        if (libusb_detach_kernel_driver(usb.handle, 0) == 0) usb.kernel_detached = true;
    }
    if (libusb_claim_interface(usb.handle, 0) < 0) return 1;
    usb.claimed = true;

    auto logger = std::make_shared<Logger>();
    logger->set_level(Logger::Level::Silent);
    logger->events().disable();

    WiFiDriver driver(logger);
    devourer::DeviceConfig cfg;
    auto dev = driver.CreateRadio(usb.handle, usb.ctx, nullptr, cfg);
    if (!dev) return 1;

    int ret = is_master ? run_master(dev) : run_slave(dev);

    std::cout << "\nArret propre..." << std::endl;
    if (is_master) dev->Stop();
    dev.reset();
    return ret;
}

