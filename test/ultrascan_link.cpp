/*
Compilation :
g++ -std=c++20 -O3 -march=native -flto ultrascan_link.cpp -I../devourer/src -L../devourer/build -ldevourer -lusb-1.0 -lpthread -o ultrascan_link

Lancement Master (TX + Scan) :
./ultrascan_link tx [canal]

Lancement Receiver (RX) :
./ultrascan_link rx [canal]

Pipeline GStreamer TX (Émetteur) :

gst-launch-1.0 v4l2src device=/dev/video0 ! \
  video/x-raw,format=YUY2,width=640,height=480,framerate=30/1 ! \
  videoconvert ! video/x-raw,format=I420 ! \

gst-launch-1.0 -e videotestsrc is-live=true pattern=ball ! \
  video/x-raw,width=1280,height=720,framerate=30/1,format=I420 ! \

  x265enc tune=zerolatency speed-preset=ultrafast bitrate=3000 key-int-max=15 option-string="repeat-headers=1" ! \
  rtph265pay config-interval=-1 pt=96 mtu=1350 ! \
  udpsink host=127.0.0.1 port=5600 sync=false


Pipeline GStreamer RX (Récepteur) :
gst-launch-1.0 udpsrc port=5601 caps="application/x-rtp,media=video,clock-rate=90000,encoding-name=H265,payload=96" ! \
  rtph265depay ! avdec_h265 ! videoconvert ! autovideosink sync=false
*/

#include <iostream>
#include <array>
#include <vector>
#include <deque>
#include <cstring>
#include <memory>
#include <algorithm>
#include <chrono>
#include <thread>
#include <mutex>
#include <atomic>
#include <csignal>
#include <cmath>
#include <string>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <libusb-1.0/libusb.h>

#include "WiFiDriver.h"
#include "DeviceConfig.h"
#include "IRadio.h"
#include "IRtlRadio.h"
#include "RxPacket.h"

using namespace std::chrono_literals;

constexpr size_t NUM_5G_CHANNELS = 25;
constexpr int64_t PLL_SETTLE_US = 300;
constexpr int64_t PLL_RETURN_SETTLE_US = 600;
constexpr int64_t DWELL_TIME_US = 2000;
constexpr uint16_t UDP_TX_PORT = 5600;
constexpr uint16_t UDP_RX_PORT = 5601;

constexpr std::array<uint8_t, 6> LINK_MAC = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};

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
    uint8_t  addr2[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55}; // Source MAC
    uint8_t  addr3[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55}; // BSSID
    uint16_t seq_ctrl = 0;
};
#pragma pack(pop)

struct ScanResult {
    int channel;
    float score;
    float total_cost;
};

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

inline void precise_wait_us(int64_t us) {
    auto target = std::chrono::steady_clock::now() + std::chrono::microseconds(us);
    if (us > 250) {
        std::this_thread::sleep_for(std::chrono::microseconds(us - 150));
    }
    while (std::chrono::steady_clock::now() < target) {
        #if defined(__x86_64__) || defined(_M_X64)
            __builtin_ia32_pause();
        #elif defined(__aarch64__)
            asm volatile("yield" ::: "memory");
        #endif
    }
}

constexpr int channel_to_freq_mhz(int ch) {
    return 5000 + ch * 5;
}

// ============================================================================
// MODE MASTER : Émission vidéo + Micro-scan spectral TDM
// ============================================================================
int run_master_tx(std::unique_ptr<IRadio>& dev, IRtlRadio* rtl, uint8_t initial_ch) {
    std::atomic<uint8_t> active_channel{initial_ch};
    dev->InitWrite(SelectedChannel{
        .Channel = active_channel.load(),
        .ChannelOffset = 0,
        .ChannelWidth = CHANNEL_WIDTH_20
    });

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
    addr.sin_port = htons(UDP_TX_PORT);
    if (bind(udp_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        std::cerr << "[MASTER] Erreur bind UDP port " << UDP_TX_PORT << "\n";
        close(udp_fd);
        return 1;
    }

    timeval tv{0, 1000};
    setsockopt(udp_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    std::mutex radio_mtx;
    std::atomic<uint64_t> tx_packets{0};
    std::atomic<uint64_t> tx_bytes{0};

    std::thread tx_thread([&]() {
        std::array<uint8_t, 1600> frame_buf{};
        std::deque<DelayedPacket> retry_queue;
        RadiotapHeader rtap{};
        Ieee80211Header dot11{};
        std::memcpy(dot11.addr2, LINK_MAC.data(), 6);
        std::memcpy(dot11.addr3, LINK_MAC.data(), 6);

        uint16_t seq_num = 0;
        constexpr size_t hdr_size = sizeof(RadiotapHeader) + sizeof(Ieee80211Header);
        std::memcpy(frame_buf.data(), &rtap, sizeof(RadiotapHeader));

        while (g_running.load(std::memory_order_relaxed)) {
            auto now = std::chrono::steady_clock::now();

            // 1. Envoi des copies décalées de 8 ms (même seq_ctrl pour déduplication RX)
            while (!retry_queue.empty() && retry_queue.front().send_at <= now) {
                auto& item = retry_queue.front();
                {
                    std::lock_guard<std::mutex> lk(radio_mtx);
                    if (dev->send_packet(item.data.data(), item.len)) {
                        tx_packets.fetch_add(1, std::memory_order_relaxed);
                    }
                }
                retry_queue.pop_front();
            }

            // 2. Réception d'un nouveau paquet UDP
            ssize_t n = recv(udp_fd, frame_buf.data() + hdr_size, frame_buf.size() - hdr_size, 0);
            if (n <= 0) continue;

            const size_t total_len = hdr_size + static_cast<size_t>(n);
            dot11.seq_ctrl = (seq_num++ & 0x0FFF) << 4;
            std::memcpy(frame_buf.data() + sizeof(RadiotapHeader), &dot11, sizeof(Ieee80211Header));

            {
                std::lock_guard<std::mutex> lk(radio_mtx);
                if (dev->send_packet(frame_buf.data(), total_len)) {
                    tx_packets.fetch_add(1, std::memory_order_relaxed);
                    tx_bytes.fetch_add(static_cast<uint64_t>(n), std::memory_order_relaxed);
                }
            }

            if (retry_queue.size() < 256) {
                DelayedPacket dp{};
                dp.send_at = std::chrono::steady_clock::now() + 8ms;
                dp.len = total_len;
                std::memcpy(dp.data.data(), frame_buf.data(), total_len);
                retry_queue.push_back(std::move(dp));
            }
        }
    });

    constexpr std::array<int, NUM_5G_CHANNELS> channels = {
        36, 40, 44, 48, 52, 56, 60, 64,
        100, 104, 108, 112, 116, 120, 124, 128, 132, 136, 140, 144,
        149, 153, 157, 161, 165
    };

    std::array<std::array<float, NUM_5G_CHANNELS>, NUM_5G_CHANNELS> penalty_matrix{};
    for (size_t i = 0; i < NUM_5G_CHANNELS; ++i) {
        int fi = channel_to_freq_mhz(channels[i]);
        for (size_t j = 0; j < NUM_5G_CHANNELS; ++j) {
            if (i == j) continue;
            int df = std::abs(fi - channel_to_freq_mhz(channels[j]));
            if (df <= 20) penalty_matrix[i][j] = 0.50f;
            else if (df <= 40) penalty_matrix[i][j] = 0.15f;
            else if (df <= 80) penalty_matrix[i][j] = 0.03f;
        }
    }

    std::array<ScanResult, NUM_5G_CHANNELS> state{};
    std::array<float, NUM_5G_CHANNELS> ema_scores{};
    for (size_t i = 0; i < NUM_5G_CHANNELS; ++i) {
        state[i] = ScanResult{channels[i], 0.0f, 0.0f};
    }

    std::cout << "[MASTER TX] Ecoute UDP :" << UDP_TX_PORT << " sur CH" << static_cast<int>(initial_ch)
              << " + Micro-scan TDM actifs...\n";
    size_t probe_idx = 0;
    uint64_t step = 0;

    while (g_running.load(std::memory_order_relaxed)) {
        std::this_thread::sleep_for(150ms);
        if (!g_running.load(std::memory_order_relaxed)) break;

        int probe_ch = channels[probe_idx];
        uint8_t cur_ch = active_channel.load(std::memory_order_relaxed);

        decltype(rtl->GetRxEnergy(true)) e{};
        {
            std::lock_guard<std::mutex> lk(radio_mtx);
            if (probe_ch != cur_ch) {
                rtl->FastRetune(static_cast<uint8_t>(probe_ch), true);
                precise_wait_us(PLL_SETTLE_US);
            }
            precise_wait_us(DWELL_TIME_US);
            e = rtl->GetRxEnergy(true);

            if (probe_ch != cur_ch) {
                rtl->FastRetune(cur_ch, true);
                precise_wait_us(PLL_RETURN_SETTLE_US);
            }
        }

        float score = ((e.cca_ofdm + e.cca_cck) * 2.0f) + ((e.fa_ofdm + e.fa_cck) * 1.0f);
        state[probe_idx].score = score;
        ema_scores[probe_idx] = (step < NUM_5G_CHANNELS)
            ? score
            : (0.70f * ema_scores[probe_idx] + 0.30f * score);

        probe_idx = (probe_idx + 1) % NUM_5G_CHANNELS;
        step++;

        if (probe_idx == 0) {
            std::array<ScanResult, NUM_5G_CHANNELS> results = state;
            for (size_t i = 0; i < NUM_5G_CHANNELS; ++i) {
                float self_e = 0.6f * results[i].score + 0.4f * ema_scores[i];
                float pen = 0.0f;
                for (size_t j = 0; j < NUM_5G_CHANNELS; ++j) {
                    pen += std::max(state[j].score, ema_scores[j]) * penalty_matrix[i][j];
                }
                results[i].total_cost = self_e + pen;
            }

            std::partial_sort(results.begin(), results.begin() + 3, results.end(),
                [](const auto& a, const auto& b) { return a.total_cost < b.total_cost; });

            uint64_t pkts = tx_packets.exchange(0);
            uint64_t kbps = (tx_bytes.exchange(0) * 8) / 3750;

            std::cout << "[MASTER CH" << static_cast<int>(cur_ch)
                      << " | " << (pkts / 4) << " pkt/s | " << kbps << " kbps] Top 3 : ";
            for (size_t i = 0; i < 3; ++i) {
                std::cout << "CH" << results[i].channel
                          << "(c=" << static_cast<int>(std::round(results[i].total_cost)) << ") ";
            }
            std::cout << "\n";
        }
    }

    if (tx_thread.joinable()) tx_thread.join();
    close(udp_fd);
    return 0;
}

// ============================================================================
// MODE RECEIVER : Réception Monitor, Déduplication FEC et Sortie UDP
// ============================================================================
int run_receiver_rx(std::unique_ptr<IRadio>& dev, uint8_t rx_channel) {
    int udp_fd = socket(AF_INET, SOCK_DGRAM, 0);
    int sndbuf = 1024 * 1024;
    setsockopt(udp_fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));

    sockaddr_in dest_addr{};
    dest_addr.sin_family = AF_INET;
    dest_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    dest_addr.sin_port = htons(UDP_RX_PORT);

    std::atomic<uint64_t> rx_unique_pkts{0};
    std::atomic<uint64_t> rx_dup_pkts{0};
    std::atomic<uint64_t> rx_bytes{0};
    std::atomic<int> last_rssi{0};

    std::array<uint32_t, 4096> seen_gen{};
    uint32_t current_gen = 1;
    uint16_t last_seq = 0xFFFF;

    auto packet_callback = [&](const Packet& pkt) {
        if (pkt.RxAtrib.pkt_rpt_type != RX_PACKET_TYPE::NORMAL_RX) return;
        if (pkt.RxAtrib.crc_err) return;

        size_t total_len = pkt.Data.size();
        if (pkt.RxAtrib.fcs_present && total_len >= 4) {
            total_len -= 4;
        }

        if (total_len <= sizeof(Ieee80211Header)) return;

        const uint8_t* raw = pkt.Data.data();
        const auto* dot11 = reinterpret_cast<const Ieee80211Header*>(raw);

        // Filtre sur l'adresse MAC du lien vidéo
        if (std::memcmp(dot11->addr2, LINK_MAC.data(), 6) != 0) return;

        uint16_t seq = (dot11->seq_ctrl >> 4) & 0x0FFF;

        if (last_seq != 0xFFFF && last_seq > 3500 && seq < 500) {
            current_gen++;
        }

        if (seen_gen[seq] == current_gen) {
            rx_dup_pkts.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        seen_gen[seq] = current_gen;
        last_seq = seq;

        const uint8_t* payload = raw + sizeof(Ieee80211Header);
        size_t payload_len = total_len - sizeof(Ieee80211Header);

        if (payload_len > 0) {
            sendto(udp_fd, payload, payload_len, 0,
                   reinterpret_cast<const sockaddr*>(&dest_addr), sizeof(dest_addr));
            rx_unique_pkts.fetch_add(1, std::memory_order_relaxed);
            rx_bytes.fetch_add(payload_len, std::memory_order_relaxed);

            if (pkt.RxAtrib.physt) {
                int rssi = std::max(pkt.RxAtrib.rssi[0], pkt.RxAtrib.rssi[1]);
                last_rssi.store(rssi, std::memory_order_relaxed);
            }
        }
    };

    std::cout << "[RECEIVER RX] Ecoute sur CH" << static_cast<int>(rx_channel)
              << " -> Sortie UDP 127.0.0.1:" << UDP_RX_PORT << "...\n";

    std::thread rx_worker([&]() {
        dev->Init(packet_callback, SelectedChannel{
            .Channel = rx_channel,
            .ChannelOffset = 0,
            .ChannelWidth = CHANNEL_WIDTH_20
        });
    });

    while (g_running.load(std::memory_order_relaxed)) {
        std::this_thread::sleep_for(1s);
        if (!g_running.load(std::memory_order_relaxed)) break;

        uint64_t uniq = rx_unique_pkts.exchange(0);
        uint64_t dups = rx_dup_pkts.exchange(0);
        uint64_t kbps = (rx_bytes.exchange(0) * 8) / 1000;
        int rssi = last_rssi.load(std::memory_order_relaxed);

        std::cout << "[RX CH" << static_cast<int>(rx_channel)
                  << "] Utiles: " << uniq << " pkt/s | Doublons FEC: " << dups
                  << " pkt/s | Debit: " << kbps << " kbps | RSSI: " << rssi << "\n";
    }

    dev->StopRxLoop();
    if (rx_worker.joinable()) rx_worker.join();
    dev->Stop();
    close(udp_fd);
    return 0;
}

// ============================================================================
// POINT D'ENTRÉE PRINCIPAL
// ============================================================================
int main(int argc, char* argv[]) {
    if (argc < 2) {
        std::cerr << "Usage : " << argv[0] << " <tx|rx> [canal_5ghz]\n"
                  << "  tx : Mode Master (Emission UDP :" << UDP_TX_PORT << " + Scan spectre)\n"
                  << "  rx : Mode Receiver (Reception Monitor -> UDP :" << UDP_RX_PORT << ")\n";
        return 1;
    }

    std::string mode = argv[1];
    if (mode != "tx" && mode != "rx") {
        std::cerr << "Mode invalide : '" << mode << "'. Utilisez 'tx' ou 'rx'.\n";
        return 1;
    }

    uint8_t channel = 140;
    if (argc >= 3) {
        channel = static_cast<uint8_t>(std::stoi(argv[2]));
    }

    std::signal(SIGINT, handle_sigint);
    std::signal(SIGTERM, handle_sigint);

    UsbSession usb;
    if (libusb_init(&usb.ctx) < 0) return 1;

    // ASUS USB-AC56 (RTL8812AU)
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
    auto* rtl = dev ? dynamic_cast<IRtlRadio*>(dev.get()) : nullptr;
    if (!rtl) {
        std::cerr << "Erreur initialisation radio RTL8812AU\n";
        return 1;
    }

    int ret = 0;
    if (mode == "tx") {
        ret = run_master_tx(dev, rtl, channel);
        dev->Stop();
    } else {
        ret = run_receiver_rx(dev, channel);
    }

    std::cout << "\nArret propre...\n";
    dev.reset();
    return ret;
}

