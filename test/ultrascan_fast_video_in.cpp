/*
g++ -std=c++20 -O3 -march=native -flto ultrascan_fast_video_in.cpp -I../devourer/src -L../devourer/build -ldevourer -lusb-1.0 -lpthread -o ultrascan_fast_video_in

./ultrascan_fast_video_in

gst-launch-1.0 -e udpsrc port=5600 caps="application/x-rtp,media=video,clock-rate=90000,encoding-name=H265,payload=96" ! \
  rtpjitterbuffer latency=15 drop-on-latency=true ! \
  rtph265depay ! h265parse ! avdec_h265 ! autovideosink sync=false

gst-launch-1.0 -e udpsrc port=5600 caps="application/x-rtp,media=video,clock-rate=90000,encoding-name=H265,payload=96" ! \
  rtph265depay ! h265parse ! avdec_h265 ! autovideosink sync=false

*/
#include <iostream>
#include <array>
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

constexpr uint8_t RX_CHANNEL = 140;
constexpr uint16_t UDP_DEST_PORT = 5600;

// Signature MAC source configurée dans ultrascan_tx.cpp (02:11:22:33:44:55)
constexpr std::array<uint8_t, 6> TX_SRC_MAC = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};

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

int main() {
    std::signal(SIGINT, handle_sigint);
    std::signal(SIGTERM, handle_sigint);

    UsbSession usb;
    if (libusb_init(&usb.ctx) < 0) return 1;

    // Clé USB Récepteur (ex: ASUS USB-AC56 0b05:17d2 — adapter le VID:PID selon lsusb)
    usb.handle = libusb_open_device_with_vid_pid(usb.ctx, 0x0b05, 0x17d2);
    if (!usb.handle) {
        std::cerr << "Adaptateur USB introuvable (verifiez le VID:PID avec lsusb)\n";
        return 1;
    }

    if (libusb_kernel_driver_active(usb.handle, 0) == 1) {
        if (libusb_detach_kernel_driver(usb.handle, 0) == 0) usb.kernel_detached = true;
    }
    if (libusb_claim_interface(usb.handle, 0) < 0) {
        std::cerr << "Impossible de reclamer l'interface USB 0\n";
        return 1;
    }
    usb.claimed = true;

    // Socket UDP d'envoi vers GStreamer local (127.0.0.1:5600)
    int udp_fd = socket(AF_INET, SOCK_DGRAM, 0);
    sockaddr_in dest_addr{};
    dest_addr.sin_family = AF_INET;
    dest_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    dest_addr.sin_port = htons(UDP_DEST_PORT);

    auto logger = std::make_shared<Logger>();
    logger->set_level(Logger::Level::Silent);
    logger->events().disable();

    WiFiDriver driver(logger);
    devourer::DeviceConfig cfg;
    auto dev = driver.CreateRadio(usb.handle, usb.ctx, nullptr, cfg);
    if (!dev) {
        std::cerr << "Echec de creation de la radio\n";
        return 1;
    }

    std::atomic<uint64_t> rx_packets{0};
    std::atomic<uint64_t> rx_bytes{0};
    std::atomic<int> last_rssi{0};

    // Callback déclenché à chaque trame Wi-Fi reçue
    auto on_packet = [&](const Packet& pkt) {
        if (pkt.RxAtrib.crc_err) return;

        // Taille du trailer FCS (4 octets sur Realtek, 0 sur MediaTek)
        const size_t fcs_len = pkt.RxAtrib.fcs_present ? 4 : 0;
        const size_t min_len = 24 + fcs_len;

        if (pkt.Data.size() <= min_len) return;

        // Vérification de l'adresse MAC source (octets 10 à 15 de l'en-tête 802.11)
        if (std::memcmp(pkt.Data.data() + 10, TX_SRC_MAC.data(), 6) != 0) return;

        const uint8_t* udp_payload = pkt.Data.data() + 24;
        const size_t udp_len = pkt.Data.size() - min_len;

        // Envoi immédiat du paquet RTP H.265 propre vers GStreamer (port 5600)
        sendto(udp_fd, udp_payload, udp_len, 0,
               reinterpret_cast<const sockaddr*>(&dest_addr), sizeof(dest_addr));

        rx_packets.fetch_add(1, std::memory_order_relaxed);
        rx_bytes.fetch_add(udp_len, std::memory_order_relaxed);
        if (pkt.RxAtrib.physt) {
            last_rssi.store(static_cast<int>(pkt.RxAtrib.rssi[0]), std::memory_order_relaxed);
        }
    };

    std::thread rx_thread([&]() {
        dev->Init(on_packet, SelectedChannel{
            .Channel = RX_CHANNEL,
            .ChannelOffset = 0,
            .ChannelWidth = CHANNEL_WIDTH_20
        });
    });

    std::cout << "Recepteur actif sur CH" << static_cast<int>(RX_CHANNEL)
              << " -> UDP 127.0.0.1:" << UDP_DEST_PORT << " (Ctrl+C pour arreter)...\n";

    while (g_running.load(std::memory_order_relaxed)) {
        std::this_thread::sleep_for(1s);
        if (!g_running.load(std::memory_order_relaxed)) break;

        uint64_t pkts = rx_packets.exchange(0);
        uint64_t kbps = (rx_bytes.exchange(0) * 8) / 1000;
        int rssi = last_rssi.load();

        std::cout << "[RX CH" << static_cast<int>(RX_CHANNEL)
                  << " | " << pkts << " pkt/s | " << kbps << " kbps | RSSI: " << rssi << "]\n";
    }

    std::cout << "\nArret propre du recepteur..." << std::endl;
    dev->Stop();

    if (usb.claimed) {
        libusb_release_interface(usb.handle, 0);
        usb.claimed = false;
    }

    std::atomic<bool> rx_done{false};
    std::thread killer([&]() {
        while (!rx_done.load(std::memory_order_relaxed)) {
            libusb_interrupt_event_handler(usb.ctx);
            std::this_thread::sleep_for(5ms);
        }
    });

    if (rx_thread.joinable()) rx_thread.join();
    rx_done.store(true, std::memory_order_relaxed);
    if (killer.joinable()) killer.join();

    close(udp_fd);
    dev.reset();
    return 0;
}

