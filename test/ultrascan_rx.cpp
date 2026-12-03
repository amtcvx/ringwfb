/*
g++ -std=c++20 -O3 -march=native -flto ultrascan_rx.cpp \
  -I../devourer/src \
  -I../devourer/examples/common \
  -I/usr/include/libusb-1.0 \
  -L../devourer/build -ldevourer -lusb-1.0 -lpthread -o ultrascan_rx

Lecture vidéo côté RX avec GStreamer :
gst-launch-1.0 udpsrc port=5600 caps="application/x-rtp,media=video,clock-rate=90000,encoding-name=H265,payload=96" ! \
  rtpjitterbuffer latency=15 drop-on-latency=true ! rtph265depay ! avdec_h265 ! autovideosink sync=false
*/
#include <iostream>
#include <array>
#include <bitset>
#include <cstring>
#include <memory>
#include <chrono>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <atomic>
#include <csignal>
#include <unistd.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/mman.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <libusb.h>

#include "WiFiDriver.h"
#include "DeviceConfig.h"
#include "DeviceSession.h"
#include "UsbOpen.h"
#include "IRadio.h"
#include "IRtlRadio.h"
#include "RxPacket.h"

using namespace std::chrono_literals;

constexpr uint16_t UDP_OUT_PORT = 5600;
constexpr uint8_t INITIAL_RX_CHANNEL = 36;
constexpr size_t NUM_5G_CHANNELS = 25;

// Identifiants partagés avec ultrascan_tx.cpp
constexpr std::array<uint8_t, 6> EXPECTED_SRC_MAC = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
constexpr std::array<uint8_t, 6> CTRL_BSSID       = {0x02, 0x99, 0x88, 0x77, 0x66, 0x55};

constexpr std::array<uint8_t, NUM_5G_CHANNELS> CHANNELS_5G = {
    36, 40, 44, 48, 52, 56, 60, 64,
    100, 104, 108, 112, 116, 120, 124, 128, 132, 136, 140, 144,
    149, 153, 157, 161, 165
};

#pragma pack(push, 1)
struct Ieee80211Header {
    uint16_t frame_control;
    uint16_t duration;
    uint8_t  addr1[6];
    uint8_t  addr2[6];
    uint8_t  addr3[6];
    uint16_t seq_ctrl;
};

struct ChannelSwitchPayload {
    uint32_t magic;           // 0x4E435355 ("USCN")
    uint8_t  target_channel;
    uint8_t  burst_index;
    uint16_t switch_delay_ms;
};
#pragma pack(pop)

// Déduplicateur O(1) sans allocation dynamique pour séquences 802.11 (12 bits : 0..4095)
class PacketDeduplicator {
public:
    bool is_duplicate(uint16_t seq_12bit) {
        auto now = std::chrono::steady_clock::now();
        if (now - last_pkt_time_ > std::chrono::seconds(1)) {
            seen_.reset();
        }
        last_pkt_time_ = now;

        if (seen_.test(seq_12bit)) {
            return true;
        }

        seen_.set(seq_12bit);
        seen_.reset((seq_12bit + 2048) & 0x0FFF);
        return false;
    }

    void reset() {
        seen_.reset();
    }

private:
    std::bitset<4096> seen_{};
    std::chrono::steady_clock::time_point last_pkt_time_ = std::chrono::steady_clock::now();
};

static std::atomic<bool> g_running{true};
static IRadio* g_radio_ptr = nullptr;

void handle_sigint(int) {
    g_running.store(false, std::memory_order_relaxed);
    if (g_radio_ptr) {
        try {
            g_radio_ptr->StopRxLoop();
        } catch (...) {}
    }
}

inline void set_realtime_priority(int prio) {
    sched_param sp{};
    sp.sched_priority = prio;
    pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
}
int main() {
    std::signal(SIGINT, handle_sigint);
    std::signal(SIGTERM, handle_sigint);
    mlockall(MCL_CURRENT | MCL_FUTURE);

    auto logger = std::make_shared<Logger>();
    logger->set_level(Logger::Level::Error);

    devourer::DeviceSession session{logger};

    libusb_context* ctx = nullptr;
    if (libusb_init(&ctx) < 0) return 1;
    session.adopt_context(ctx);

    // ASUS USB-AC56 (RTL8812AU - Jaguar1)
    libusb_device_handle* dev_handle = libusb_open_device_with_vid_pid(ctx, 0x0b05, 0x17d2);
    if (!dev_handle) {
        std::cerr << "Adaptateur RX 0b05:17d2 introuvable\n";
        return 1;
    }

    // Reset matériel USB + réouverture propre
    std::shared_ptr<devourer::UsbDeviceLock> usb_lock;
    int rc = devourer::claim_interface_reset_reopen(ctx, dev_handle, logger, true, usb_lock);
    if (rc != 0) {
        std::cerr << "Echec claim_interface_reset_reopen (" << rc << ")\n";
        session.adopt_handle(dev_handle);
        return 1;
    }
    session.adopt_handle(dev_handle);
    session.adopt_lock(usb_lock);

    WiFiDriver wifi_driver(logger);
    devourer::DeviceConfig cfg;
    auto owned_device = wifi_driver.CreateRadio(dev_handle, ctx, usb_lock, cfg);
    if (!owned_device) {
        std::cerr << "Aucun pilote compatible pour cet adaptateur\n";
        return 1;
    }

    session.adopt_device(std::move(owned_device));
    IRadio* const dev = session.device();

    auto caps = dev->GetAdapterCaps();
    if (caps.supported) {
        std::cout << "Puce RX detectee : " << caps.chip_name << "\n";
    }

    // Socket UDP local vers GStreamer
    int udp_fd = socket(AF_INET, SOCK_DGRAM, 0);
    sockaddr_in dest_addr{};
    dest_addr.sin_family = AF_INET;
    dest_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    dest_addr.sin_port = htons(UDP_OUT_PORT);

    PacketDeduplicator dedup;
    std::atomic<uint8_t> current_channel{INITIAL_RX_CHANNEL};
    std::atomic<uint64_t> rx_raw_total{0};
    std::atomic<uint64_t> rx_unique{0};
    std::atomic<uint64_t> rx_dups{0};
    std::atomic<uint64_t> rx_hb{0};
    std::atomic<int64_t> last_valid_rx_ms{0};

    // État atomique pour demander un saut de fréquence sans bloquer le thread libusb
    std::mutex ctrl_mtx;
    std::condition_variable ctrl_cv;
    std::atomic<uint8_t> pending_target_ch{0};
    std::atomic<uint16_t> pending_delay_ms{0};

    auto now_ms = []() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    };
    last_valid_rx_ms.store(now_ms(), std::memory_order_relaxed);

    // Callback RX haute performance (zéro appel USB, zéro verrou bloquant)
    Action_ParsedRadioPacket packet_cb = [&](const Packet& pkt) {
        // Ignorer les paquets internes C2H du firmware
        if (pkt.RxAtrib.pkt_rpt_type == RX_PACKET_TYPE::C2H_PACKET) return;

        rx_raw_total.fetch_add(1, std::memory_order_relaxed);

        size_t len = pkt.Data.size();
        if (len <= sizeof(Ieee80211Header)) return;

        // Retirer les 4 octets de FCS matériels si présents
        if (pkt.RxAtrib.fcs_present) {
            if (len <= sizeof(Ieee80211Header) + 4) return;
            len -= 4;
        }

        const auto* dot11 = reinterpret_cast<const Ieee80211Header*>(pkt.Data.data());

        // 1. Filtrer uniquement nos trames Data (type Data = 0x08) provenant de notre TX
        if ((dot11->frame_control & 0x000C) != 0x0008) return;
        if (std::memcmp(dot11->addr2, EXPECTED_SRC_MAC.data(), 6) != 0) return;

        const uint8_t* payload = pkt.Data.data() + sizeof(Ieee80211Header);
        size_t payload_len = len - sizeof(Ieee80211Header);

        // 2. Détection d'une trame de commande de changement de canal (CTRL_BSSID)
        if (std::memcmp(dot11->addr3, CTRL_BSSID.data(), 6) == 0) {
            if (payload_len >= sizeof(ChannelSwitchPayload)) {
                const auto* cmd = reinterpret_cast<const ChannelSwitchPayload*>(payload);
                if (cmd->magic == 0x4E435355 && cmd->target_channel != current_channel.load(std::memory_order_relaxed)) {
                    uint8_t expected = 0;
                    if (pending_target_ch.compare_exchange_strong(expected, cmd->target_channel)) {
                        pending_delay_ms.store(cmd->switch_delay_ms, std::memory_order_relaxed);
                        ctrl_cv.notify_one();
                    }
                }
            }
            return;
        }

        // 3. Mise à jour du watchdog de réception
        last_valid_rx_ms.store(now_ms(), std::memory_order_relaxed);

        // 4. Balise de présence Heartbeat ("KALV") : maintient le verrouillage sans passer en UDP
        if (payload_len == 4 && *reinterpret_cast<const uint32_t*>(payload) == 0x4B414C56) {
            rx_hb.fetch_add(1, std::memory_order_relaxed);
            return;
        }

        // 5. Déduplication en O(1) grâce au seq_ctrl unifié (original vs copie FEC +8ms)
        uint16_t seq_num = (dot11->seq_ctrl >> 4) & 0x0FFF;
        if (dedup.is_duplicate(seq_num)) {
            rx_dups.fetch_add(1, std::memory_order_relaxed);
            return;
        }

        // 6. Envoi immédiat du paquet RTP vers GStreamer
        sendto(udp_fd, payload, payload_len, 0,
               reinterpret_cast<const sockaddr*>(&dest_addr), sizeof(dest_addr));
        rx_unique.fetch_add(1, std::memory_order_relaxed);
    };
    std::atomic<bool> rx_ready{false};

    // Thread de contrôle : attend la fin du bring-up, puis gère les sauts synchronisés et le balayage
    std::thread control_thread([&]() {
        set_realtime_priority(50);

        // Attendre que Init() ait terminé le téléchargement du firmware et démarré la réception
        while (g_running.load(std::memory_order_relaxed) && !rx_ready.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(50ms);
        }
        last_valid_rx_ms.store(now_ms(), std::memory_order_relaxed);

        size_t hunt_idx = 0;
        auto last_stats_time = std::chrono::steady_clock::now();
        auto last_hunt_step = std::chrono::steady_clock::now();

        while (g_running.load(std::memory_order_relaxed)) {
            std::unique_lock<std::mutex> lk(ctrl_mtx);
            ctrl_cv.wait_for(lk, 25ms, [&]() {
                return pending_target_ch.load(std::memory_order_relaxed) != 0 ||
                       !g_running.load(std::memory_order_relaxed);
            });
            lk.unlock();

            if (!g_running.load(std::memory_order_relaxed)) break;

            // A. Exécution d'un changement de canal ordonné par le TX (via FastRetune)
            uint8_t target_ch = pending_target_ch.load(std::memory_order_relaxed);
            if (target_ch != 0) {
                uint16_t delay = pending_delay_ms.load(std::memory_order_relaxed);
                if (delay > 0) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(delay));
                }

                try {
                    dev->FastRetune(target_ch, true);
                } catch (const std::exception& e) {
                    std::cerr << "[WARN FastRetune] " << e.what() << "\n";
                }

                current_channel.store(target_ch, std::memory_order_relaxed);
                dedup.reset();
                last_valid_rx_ms.store(now_ms(), std::memory_order_relaxed);
                pending_target_ch.store(0, std::memory_order_relaxed);

                std::cout << ">>> [RX AUTO-SWITCH] Bascule synchronisee sur CH"
                          << static_cast<int>(target_ch) << " <<<\n";
                continue;
            }

            // B. Mode recherche rapide : 130 ms d'écoute par canal dès 400 ms de silence
            auto now = std::chrono::steady_clock::now();
            int64_t silence_ms = now_ms() - last_valid_rx_ms.load(std::memory_order_relaxed);

            if (silence_ms > 400 && (now - last_hunt_step) >= 130ms) {
                last_hunt_step = now;
                uint8_t scan_ch = CHANNELS_5G[hunt_idx];
                hunt_idx = (hunt_idx + 1) % NUM_5G_CHANNELS;

                try {
                    dev->FastRetune(scan_ch, true);
                } catch (const std::exception& e) {
                    std::cerr << "[WARN Hunt FastRetune] " << e.what() << "\n";
                }

                current_channel.store(scan_ch, std::memory_order_relaxed);
                dedup.reset();
                std::cout << "[RX HUNT] Silence (" << silence_ms << " ms) -> Ecoute CH"
                          << static_cast<int>(scan_ch) << "...\n";
            }

            // C. Affichage des statistiques toutes les 1000 ms
            if (now - last_stats_time >= 1000ms) {
                last_stats_time = now;
                uint64_t raw = rx_raw_total.exchange(0);
                uint64_t u = rx_unique.exchange(0);
                uint64_t d = rx_dups.exchange(0);
                uint64_t hb = rx_hb.exchange(0);
                std::cout << "[RX CH" << static_cast<int>(current_channel.load(std::memory_order_relaxed))
                          << "] Utiles: " << u << " pkt/s"
                          << " | FEC rejetes: " << d << " pkt/s"
                          << " | Balises: " << hb << "/s"
                          << " (Brut: " << raw << ")\n";
            }
        }
    });

    std::cout << "RX Jaguar1 actif sur CH" << static_cast<int>(INITIAL_RX_CHANNEL)
              << " -> UDP :" << UDP_OUT_PORT << "...\n";

    SelectedChannel ch_cfg{
        .Channel = INITIAL_RX_CHANNEL,
        .ChannelOffset = 0,
        .ChannelWidth = CHANNEL_WIDTH_20,
        .Band = 0
    };

    // Enveloppe du callback pour signaler la fin réelle du bring-up matériel
    Action_ParsedRadioPacket wrapped_cb = [&](const Packet& pkt) {
        if (!rx_ready.load(std::memory_order_relaxed)) {
            rx_ready.store(true, std::memory_order_release);
        }
        packet_cb(pkt);
    };

    // Secours : débloquer le contrôleur au bout de 1.8s même sur un canal totalement silencieux
    std::thread ready_watchdog([&]() {
        std::this_thread::sleep_for(1800ms);
        rx_ready.store(true, std::memory_order_release);
    });
    ready_watchdog.detach();

    g_radio_ptr = dev;
    try {
        dev->Init(wrapped_cb, ch_cfg);
    } catch (const std::exception& e) {
        std::cerr << "\n[ERREUR JAGUAR1 RX] " << e.what() << "\n";
    }
    g_radio_ptr = nullptr;

    std::cout << "\nArret propre RX...\n";
    g_running.store(false, std::memory_order_relaxed);
    ctrl_cv.notify_all();
    if (control_thread.joinable()) control_thread.join();

    try {
        dev->Stop();
    } catch (...) {}
    close(udp_fd);
    session.close();
    return 0;
}

