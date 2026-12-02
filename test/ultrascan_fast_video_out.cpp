/*
g++ -std=c++20 -O3 -march=native -flto ultrascan_fast_video_out.cpp -I../devourer/src -L../devourer/build -ldevourer -lusb-1.0 -lpthread -o ultrascan_fast_video_out

./ultrascan_fast_video_out


gst-launch-1.0 v4l2src device=/dev/video0 ! \
  video/x-raw,format=YUY2,width=640,height=480,framerate=30/1 ! \
  videoconvert ! video/x-raw,format=I420 ! \

gst-launch-1.0 -e videotestsrc is-live=true pattern=ball ! \
  video/x-raw,width=1280,height=720,framerate=30/1,format=I420 ! \

  x265enc tune=zerolatency speed-preset=ultrafast bitrate=3000 key-int-max=15 option-string="repeat-headers=1" ! \
  rtph265pay config-interval=-1 pt=96 mtu=1350 ! \
  udpsink host=127.0.0.1 port=5600 sync=false

*/
/*
g++ -std=c++20 -O3 -march=native -flto ultrascan_tx.cpp -I../devourer/src -L../devourer/build -ldevourer -lusb-1.0 -lpthread -o ultrascan_tx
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

using namespace std::chrono_literals;

constexpr size_t NUM_5G_CHANNELS = 25;
constexpr int64_t PLL_SETTLE_US = 300;
constexpr int64_t PLL_RETURN_SETTLE_US = 600;
constexpr int64_t DWELL_TIME_US = 2000;
constexpr uint16_t UDP_VIDEO_PORT = 5600;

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

int main() {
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
    if (!rtl) return 1;

    // Démarrage en mode TX+Contrôle (sans boucle RX bloquante)
    std::atomic<uint8_t> active_channel{140};
    dev->InitWrite(SelectedChannel{
        .Channel = active_channel.load(),
        .ChannelOffset = 0,
        .ChannelWidth = CHANNEL_WIDTH_20
    });

    // Désactive le CCA et configure la modulation 802.11n HT MCS 3 (20 MHz, SGI, LDPC, STBC)
    dev->SetCcaMode(true);
    devourer::TxMode tx_mode{};
    tx_mode.mode = devourer::TxMode::Mode::HT;
    tx_mode.ht_mcs = 3;
    tx_mode.bw_mhz = 20;
    tx_mode.sgi = true;
    tx_mode.ldpc = true;
    tx_mode.stbc = true;
    dev->SetTxMode(tx_mode);
    // Socket UDP local avec tampon 1 Mo pour absorber les rafales IDR
    int udp_fd = socket(AF_INET, SOCK_DGRAM, 0);
    int rcvbuf = 1024 * 1024;
    setsockopt(udp_fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(UDP_VIDEO_PORT);
    if (bind(udp_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        std::cerr << "Erreur bind UDP port " << UDP_VIDEO_PORT << "\n";
        return 1;
    }
    // Timeout très court (1 ms) pour purger la file de retransmission 8 ms
    timeval tv{0, 1000};
    setsockopt(udp_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    std::mutex radio_mtx;
    std::atomic<uint64_t> tx_packets{0};
    std::atomic<uint64_t> tx_bytes{0};

    // Thread TX : 1ère émission immédiate + 2ème émission décalée de 8 ms (hors saut PLL)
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

            // 1. Envoi des copies décalées de 8 ms arrivées à échéance
            while (!retry_queue.empty() && retry_queue.front().send_at <= now) {
                auto& item = retry_queue.front();
                dot11.seq_ctrl = (seq_num++ & 0x0FFF) << 4;
                std::memcpy(item.data.data() + sizeof(RadiotapHeader), &dot11, sizeof(Ieee80211Header));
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

            // Mise en file de la copie de sécurité à +8 ms (hors de toute sonde de 5 ms)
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

    // Matrice de pénalité spectrale 5 GHz (25x25)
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

    std::cout << "TX UDP :" << UDP_VIDEO_PORT << " (FEC differe 8ms) + Micro-scan TDM actifs (Ctrl+C pour arreter)...\n";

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

            // Retour immédiat sur le canal vidéo actif avec stabilisation PLL complète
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

            std::cout << "[TX CH" << static_cast<int>(cur_ch)
                      << " | " << (pkts / 4) << " pkt/s | " << kbps << " kbps] Top 3 : ";
            for (size_t i = 0; i < 3; ++i) {
                std::cout << "CH" << results[i].channel
                          << "(c=" << static_cast<int>(std::round(results[i].total_cost)) << ") ";
            }
            std::cout << "\n";
        }
    }

    std::cout << "\nArret propre..." << std::endl;
    if (tx_thread.joinable()) tx_thread.join();
    close(udp_fd);

    dev->Stop();
    dev.reset();
    return 0;
}

