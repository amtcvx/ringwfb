/*
g++ -std=c++20 -O3 -march=native -flto ultrascan_tx.cpp -I../devourer/src -L../devourer/build -ldevourer -lusb-1.0 -lpthread -o ultrascan_tx

Exemple d'envoi vidéo GStreamer vers ultrascan_tx :
gst-launch-1.0 -e videotestsrc is-live=true pattern=ball ! \
  video/x-raw,width=1280,height=720,framerate=30/1,format=I420 ! \
  x265enc tune=zerolatency speed-preset=ultrafast bitrate=3000 key-int-max=15 option-string="repeat-headers=1" ! \
  rtph265pay config-interval=-1 pt=96 mtu=1350 ! \
  udpsink host=127.0.0.1 port=5600 sync=false
*/
#include <iostream>
#include <array>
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
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/mman.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <libusb-1.0/libusb.h>

#include "WiFiDriver.h"
#include "DeviceConfig.h"
#include "IRadio.h"
#include "IRtlRadio.h"

using namespace std::chrono_literals;

constexpr size_t NUM_5G_CHANNELS = 25;
constexpr uint8_t INITIAL_TX_CHANNEL = 36; // Aligné avec INITIAL_RX_CHANNEL = 36 (non-DFS)
constexpr int64_t PLL_SETTLE_US = 300;
constexpr int64_t PLL_RETURN_SETTLE_US = 600;
constexpr int64_t DWELL_TIME_US = 2000;
constexpr uint16_t UDP_VIDEO_PORT = 5600;
constexpr size_t MAX_RETRY_QUEUE = 512;

// Identifiant BSSID dédié aux trames de contrôle de changement de canal (partagé avec RX)
constexpr std::array<uint8_t, 6> CTRL_BSSID = {0x02, 0x99, 0x88, 0x77, 0x66, 0x55};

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
    uint8_t  addr3[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55}; // BSSID (Modifié pour contrôle)
    uint16_t seq_ctrl = 0;
};

struct ChannelSwitchPayload {
    uint32_t magic = 0x4E435355; // "USCN" en little-endian
    uint8_t  target_channel;
    uint8_t  burst_index;
    uint16_t switch_delay_ms;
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

inline void set_realtime_priority(int prio) {
    sched_param sp{};
    sp.sched_priority = prio;
    pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
}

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
    mlockall(MCL_CURRENT | MCL_FUTURE);

    UsbSession usb;
    if (libusb_init(&usb.ctx) < 0) return 1;

    // ASUS USB-AC56 (RTL8812AU - Jaguar1)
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

    // Démarrage sur INITIAL_TX_CHANNEL (36) aligné avec le RX
    std::atomic<uint8_t> active_channel{INITIAL_TX_CHANNEL};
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

    // Socket UDP local non-bloquant avec tampon 1 Mo pour absorber les rafales IDR
    int udp_fd = socket(AF_INET, SOCK_DGRAM, 0);
    int rcvbuf = 1024 * 1024;
    setsockopt(udp_fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));

    int flags = fcntl(udp_fd, F_GETFL, 0);
    fcntl(udp_fd, F_SETFL, flags | O_NONBLOCK);

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(UDP_VIDEO_PORT);
    if (bind(udp_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        std::cerr << "Erreur bind UDP port " << UDP_VIDEO_PORT << "\n";
        return 1;
    }
    std::mutex radio_mtx;
    std::atomic<uint64_t> tx_packets{0};
    std::atomic<uint64_t> tx_bytes{0};
    std::atomic<uint64_t> tx_errors{0};

    // Thread TX vidéo haute priorité : 1ère émission immédiate + 2ème émission décalée de 8 ms + Heartbeat
    std::thread tx_thread([&]() {
        set_realtime_priority(60);

        std::array<uint8_t, 1600> frame_buf{};
        std::deque<DelayedPacket> retry_queue;
        RadiotapHeader rtap{};
        Ieee80211Header dot11{};
        uint16_t seq_num = 0;

        constexpr size_t hdr_size = sizeof(RadiotapHeader) + sizeof(Ieee80211Header);
        std::memcpy(frame_buf.data(), &rtap, sizeof(RadiotapHeader));

        pollfd pfd{};
        pfd.fd = udp_fd;
        pfd.events = POLLIN;

        auto last_hb = std::chrono::steady_clock::now();

        while (g_running.load(std::memory_order_relaxed)) {
            auto now = std::chrono::steady_clock::now();

            // 1. Envoi des copies décalées arrivées à échéance (conserve le seq_ctrl d'origine)
            while (!retry_queue.empty() && retry_queue.front().send_at <= now) {
                auto& item = retry_queue.front();
                if (radio_mtx.try_lock()) {
                    if (dev->send_packet(item.data.data(), item.len)) {
                        tx_packets.fetch_add(1, std::memory_order_relaxed);
                    } else {
                        tx_errors.fetch_add(1, std::memory_order_relaxed);
                    }
                    radio_mtx.unlock();
                    retry_queue.pop_front();
                } else {
                    // Radio verrouillée par le micro-scan : on reprend dès qu'elle est libérée
                    break;
                }
            }

            // 2. Calcul du timeout exact jusqu'au prochain paquet FEC à émettre
            int timeout_ms = 5;
            if (!retry_queue.empty()) {
                auto wait_us = std::chrono::duration_cast<std::chrono::microseconds>(
                    retry_queue.front().send_at - std::chrono::steady_clock::now()).count();
                timeout_ms = (wait_us <= 0) ? 0 : static_cast<int>((wait_us + 999) / 1000);
            }

            // 3. Attente non-bloquante d'un nouveau paquet UDP
            if (poll(&pfd, 1, timeout_ms) > 0 && (pfd.revents & POLLIN)) {
                while (true) {
                    ssize_t n = recv(udp_fd, frame_buf.data() + hdr_size, frame_buf.size() - hdr_size, 0);
                    if (n <= 0) break;

                    const size_t total_len = hdr_size + static_cast<size_t>(n);

                    // Numéro de séquence unifié entre l'original et sa copie FEC à +8 ms
                    dot11.seq_ctrl = (seq_num++ & 0x0FFF) << 4;
                    std::memcpy(frame_buf.data() + sizeof(RadiotapHeader), &dot11, sizeof(Ieee80211Header));

                    bool sent_immediately = false;
                    if (radio_mtx.try_lock()) {
                        if (dev->send_packet(frame_buf.data(), total_len)) {
                            tx_packets.fetch_add(1, std::memory_order_relaxed);
                            tx_bytes.fetch_add(static_cast<uint64_t>(n), std::memory_order_relaxed);
                            sent_immediately = true;
                            last_hb = std::chrono::steady_clock::now();
                        } else {
                            tx_errors.fetch_add(1, std::memory_order_relaxed);
                        }
                        radio_mtx.unlock();
                    }

                    // Si envoyé : copie de sécurité à +8ms. Si bloqué par scan : envoi dès la fin du scan (+3ms)
                    if (retry_queue.size() < MAX_RETRY_QUEUE) {
                        DelayedPacket dp{};
                        dp.send_at = std::chrono::steady_clock::now() + (sent_immediately ? 8ms : 3ms);
                        dp.len = total_len;
                        std::memcpy(dp.data.data(), frame_buf.data(), total_len);
                        retry_queue.push_back(std::move(dp));
                    }
                }
            }

            // 4. Balise de présence Heartbeat ("KALV") toutes les 100 ms en l'absence de vidéo
            auto now_hb = std::chrono::steady_clock::now();
            if (now_hb - last_hb >= 100ms) {
                last_hb = now_hb;
                if (radio_mtx.try_lock()) {
                    dot11.seq_ctrl = (seq_num++ & 0x0FFF) << 4;
                    std::memcpy(frame_buf.data() + sizeof(RadiotapHeader), &dot11, sizeof(Ieee80211Header));
                    uint32_t hb_magic = 0x4B414C56; // "KALV"
                    std::memcpy(frame_buf.data() + hdr_size, &hb_magic, sizeof(hb_magic));
                    if (dev->send_packet(frame_buf.data(), hdr_size + sizeof(hb_magic))) {
                        tx_packets.fetch_add(1, std::memory_order_relaxed);
                    }
                    radio_mtx.unlock();
                }
            }
        }
    });

    set_realtime_priority(50);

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

    // Salve redondante (10 paquets espacés de 2 ms) pour synchroniser le changement de canal avec le RX
    auto trigger_channel_switch = [&](uint8_t new_ch) {
        std::array<uint8_t, sizeof(RadiotapHeader) + sizeof(Ieee80211Header) + sizeof(ChannelSwitchPayload)> cmd_buf{};
        RadiotapHeader rtap{};
        Ieee80211Header dot11{};
        std::memcpy(dot11.addr3, CTRL_BSSID.data(), 6);

        std::lock_guard<std::mutex> lk(radio_mtx);
        constexpr int BURST_COUNT = 10;
        constexpr int BURST_STEP_MS = 2;

        for (int b = 0; b < BURST_COUNT; ++b) {
            dot11.seq_ctrl = (b & 0x0FFF) << 4;
            ChannelSwitchPayload payload{};
            payload.target_channel = new_ch;
            payload.burst_index = static_cast<uint8_t>(b);
            payload.switch_delay_ms = static_cast<uint16_t>((BURST_COUNT - 1 - b) * BURST_STEP_MS);

            std::memcpy(cmd_buf.data(), &rtap, sizeof(rtap));
            std::memcpy(cmd_buf.data() + sizeof(rtap), &dot11, sizeof(dot11));
            std::memcpy(cmd_buf.data() + sizeof(rtap) + sizeof(dot11), &payload, sizeof(payload));

            dev->send_packet(cmd_buf.data(), cmd_buf.size());
            if (b < BURST_COUNT - 1) {
                precise_wait_us(BURST_STEP_MS * 1000);
            }
        }

        // Basculement matériel du TX juste après le dernier paquet de la salve
        rtl->FastRetune(new_ch, true);
        precise_wait_us(PLL_RETURN_SETTLE_US);
        active_channel.store(new_ch, std::memory_order_relaxed);
    };
    std::cout << "TX UDP :" << UDP_VIDEO_PORT << " sur CH" << static_cast<int>(INITIAL_TX_CHANNEL)
              << " + Heartbeat 100ms + Detection Jam Rapide actifs (Ctrl+C pour arreter)...\n";

    size_t probe_idx = 0;
    uint64_t step = 0;
    int jam_streak = 0;
    auto last_switch_time = std::chrono::steady_clock::now() - 5s;
    auto last_log_time = std::chrono::steady_clock::now();

    while (g_running.load(std::memory_order_relaxed)) {
        // Cadence rapide : 50 ms (occupation radio ~5.8%, largement couverte par le FEC +8ms)
        std::this_thread::sleep_for(50ms);
        if (!g_running.load(std::memory_order_relaxed)) break;

        uint8_t cur_ch = active_channel.load(std::memory_order_relaxed);

        // Alternance : étape paire = sonde du canal actif (100ms), étape impaire = exploration spectrale
        bool probing_active = (step % 2 == 0);
        int probe_ch = probing_active ? cur_ch : channels[probe_idx];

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

        // Mise à jour de l'index correspondant dans le tableau des 25 canaux
        size_t ch_slot = probing_active
            ? static_cast<size_t>(std::distance(channels.begin(), std::find(channels.begin(), channels.end(), cur_ch)))
            : probe_idx;

        if (ch_slot < NUM_5G_CHANNELS) {
            state[ch_slot].score = score;
            ema_scores[ch_slot] = (step < NUM_5G_CHANNELS * 2)
                ? score
                : (0.65f * ema_scores[ch_slot] + 0.35f * score);
        }

        if (!probing_active) {
            probe_idx = (probe_idx + 1) % NUM_5G_CHANNELS;
        }
        step++;

        // Évaluation immédiate des coûts spectraux à chaque mesure sur le canal actif (toutes les 100 ms)
        if (probing_active) {
            std::array<ScanResult, NUM_5G_CHANNELS> results = state;
            float current_ch_cost = 0.0f;

            for (size_t i = 0; i < NUM_5G_CHANNELS; ++i) {
                float self_e = 0.7f * results[i].score + 0.3f * ema_scores[i];
                float pen = 0.0f;
                for (size_t j = 0; j < NUM_5G_CHANNELS; ++j) {
                    pen += std::max(state[j].score, ema_scores[j]) * penalty_matrix[i][j];
                }
                results[i].total_cost = self_e + pen;
                if (results[i].channel == cur_ch) {
                    current_ch_cost = results[i].total_cost;
                }
            }

            std::partial_sort(results.begin(), results.begin() + 3, results.end(),
                [](const auto& a, const auto& b) { return a.total_cost < b.total_cost; });

            // Attendre l'initialisation complète des 25 canaux (step >= 50) + seuil de brouillage > 80
            if (step >= NUM_5G_CHANNELS * 2 && current_ch_cost > 80.0f && results[0].total_cost < (current_ch_cost * 0.60f)) {
                jam_streak++;
            } else {
                jam_streak = 0;
            }

            auto now = std::chrono::steady_clock::now();
            bool cooldown_ok = (now - last_switch_time) >= 2000ms;

            if (jam_streak >= 2 && cooldown_ok) {
                uint8_t best_ch = static_cast<uint8_t>(results[0].channel);
                if (best_ch != cur_ch) {
                    std::cout << ">>> [FAST-SWITCH 100ms] Jam sur CH" << static_cast<int>(cur_ch)
                              << " (c=" << static_cast<int>(std::round(current_ch_cost)) << ")"
                              << " -> Saut vers CH" << static_cast<int>(best_ch)
                              << " (c=" << static_cast<int>(std::round(results[0].total_cost)) << ") <<<\n";
                    trigger_channel_switch(best_ch);
                    last_switch_time = std::chrono::steady_clock::now();
                    jam_streak = 0;
                }
            }

            // Affichage télémétrie toutes les 1000 ms
            if (now - last_log_time >= 1000ms) {
                last_log_time = now;
                uint64_t pkts = tx_packets.exchange(0);
                uint64_t kbps = (tx_bytes.exchange(0) * 8) / 1000;
                uint64_t errs = tx_errors.exchange(0);

                std::cout << "[TX CH" << static_cast<int>(cur_ch)
                          << " (c=" << static_cast<int>(std::round(current_ch_cost)) << ")"
                          << " | " << pkts << " pkt/s"
                          << " | " << kbps << " kbps"
                          << (errs > 0 ? " | ERR:" + std::to_string(errs) : "")
                          << "] Top 3 : ";
                for (size_t i = 0; i < 3; ++i) {
                    std::cout << "CH" << results[i].channel
                              << "(c=" << static_cast<int>(std::round(results[i].total_cost)) << ") ";
                }
                std::cout << "\n";
            }
        }
    }

    std::cout << "\nArret propre..." << std::endl;
    if (tx_thread.joinable()) tx_thread.join();
    close(udp_fd);

    dev->Stop();
    dev.reset();
    return 0;
}

