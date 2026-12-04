/*
 *
g++ -std=c++20 -O2 sync_link_20mhz.cpp -I../devourer/src ../devourer/build/libdevourer.a $(pkg-config --cflags --libs libusb-1.0) -lpthread -o sync_link_20mhz

*/
#include <iostream>
#include <vector>
#include <string>
#include <thread>
#include <chrono>
#include <atomic>
#include <mutex>
#include <cstring>
#include <libusb-1.0/libusb.h>

#include "WiFiDriver.h"
#include "IRadio.h"
#include "UsbOpen.h"
#include "RateDefinitions.h"
#include "RxPacket.h"

// Liste complète 2.4 GHz + 5 GHz verrouillée en 20 MHz
static const std::vector<uint8_t> CHANNELS_20MHZ = {
    1, 6, 11, 13,
    36, 40, 44, 48, 52, 56, 60, 64,
    100, 104, 108, 112, 116, 120, 124, 128, 132, 136, 140,
    149, 153, 157, 161, 165
};

// En-tête Radiotap minimal (8 octets) + En-tête 802.11 Data (24 octets) + Payload Sync
struct __attribute__((packed)) SyncAirFrame {
    // 1. Radiotap header (8 octets, aucun champ optionnel -> utilise le TxMode par défaut)
    uint8_t rt_version = 0;
    uint8_t rt_pad = 0;
    uint16_t rt_len = 8;
    uint32_t rt_present = 0;

    // 2. Trame 802.11 Data (24 octets)
    uint16_t frame_ctrl = 0x0008; // Data frame
    uint16_t duration = 0;
    uint8_t addr1[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff}; // Broadcast
    uint8_t addr2[6] = {0x57, 0x42, 0x75, 0x05, 0xd6, 0x00}; // SA canonique OpenIPC
    uint8_t addr3[6] = {0x57, 0x42, 0x75, 0x05, 0xd6, 0x00}; // BSSID
    uint16_t seq_ctrl = 0;

    // 3. Charge utile de synchronisation
    uint32_t magic = 0x434E5953; // "SYNC"
    uint8_t target_idx = 0;
    uint64_t activate_tsf = 0;
};

int main(int argc, char** argv) {
    bool is_server = (argc > 1 && std::string(argv[1]) == "--server");
    std::cout << "Mode : " << (is_server ? "SERVEUR (Drone)" : "CLIENT (Sol)") << " | 20 MHz fixe\n";

    libusb_context* ctx = nullptr;
    libusb_init(&ctx);

    // Ouverture ASUS USB-AC56 (0b05:17d2 / RTL8812AU)
    libusb_device_handle* handle = libusb_open_device_with_vid_pid(ctx, 0x0b05, 0x17d2);
    if (!handle) {
        std::cerr << "Erreur : périphérique 0b05:17d2 introuvable.\n";
        return 1;
    }

    auto logger = std::make_shared<Logger>();
    std::shared_ptr<devourer::UsbDeviceLock> dev_lock;
    if (devourer::claim_interface_then_reset(handle, 0, logger, true, dev_lock, "0b05:17d2") != 0) {
        std::cerr << "Erreur USB claim/reset.\n";
        return 1;
    }

    WiFiDriver driver(logger);
    auto radio = driver.CreateRadio(handle);
    if (!radio) {
        std::cerr << "Erreur initialisation RTL8812AU.\n";
        return 1;
    }

    // Démarrage sur canal 149 en 20 MHz (index 23)
    std::atomic<size_t> cur_idx{23};
    SelectedChannel init_ch{
        .Channel = CHANNELS_20MHZ[cur_idx],
        .ChannelOffset = 0,
        .ChannelWidth = CHANNEL_WIDTH_20
    };

    try {
        radio->InitWrite(init_ch);
    } catch (const std::exception& e) {
        std::cerr << "Erreur InitWrite : " << e.what() << "\n";
        return 1;
    }

    std::atomic<uint64_t> last_rx_ms{0};
    std::atomic<bool> pending_hop{false};
    std::atomic<size_t> pending_idx{0};
    std::atomic<uint64_t> pending_tsf{0};

    auto now_ms = []() -> uint64_t {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    };
    last_rx_ms = now_ms();

    // Thread dédié à la réception (ne jamais appeler send_packet/FastRetune depuis ce callback)
    std::thread rx_thread([&]() {
        radio->StartRxLoop([&](const Packet& pkt) {
            last_rx_ms = now_ms();

            // Les paquets reçus via StartRxLoop commencent à l'en-tête 802.11 (24 octets)
            constexpr size_t hdr_len = 24;
            constexpr size_t payload_len = sizeof(uint32_t) + sizeof(uint8_t) + sizeof(uint64_t);

            if (pkt.Data.size() >= hdr_len + payload_len) {
                const uint8_t* p = pkt.Data.data() + hdr_len;
                uint32_t magic;
                std::memcpy(&magic, p, sizeof(magic));

                if (magic == 0x434E5953) {
                    uint8_t idx = p[4];
                    uint64_t target_tsf;
                    std::memcpy(&target_tsf, p + 5, sizeof(target_tsf));

                    if (idx < CHANNELS_20MHZ.size()) {
                        pending_idx = idx;
                        pending_tsf = target_tsf;
                        pending_hop = true;
                    }
                }
            }
        });
    });

    // Boucle principale (exécute les sauts et l'émission en dehors du thread RX)
    while (true) {
        // 1. Exécution d'un saut programmé par le serveur
        if (pending_hop.exchange(false)) {
            size_t next = pending_idx.load();
            uint64_t target_tsf = pending_tsf.load();
            uint8_t target_ch = CHANNELS_20MHZ[next];

            std::cout << "[SYNC] Saut programmé vers canal " << (int)target_ch << " (20 MHz)\n";
            while (radio->ReadTsf() < target_tsf) {
                std::this_thread::sleep_for(std::chrono::microseconds(500));
            }

            // FastRetune gère l'intra-bande (~1.6 ms) et bascule seul sur SetMonitorChannel si 2.4G <-> 5G
            radio->FastRetune(target_ch);
            cur_idx = next;
        }

        // 2. Logique Serveur : évalue la qualité RX et déclenche un saut si nécessaire
        if (is_server) {
            auto qual = radio->GetRxQuality();
            // Exemple : déclenche un changement si le RSSI moyen passe sous -80 dBm (avec trafic actif)
            if (qual.valid && qual.rssi_max_dbm < -80.0f) {

                size_t next = (cur_idx + 1) % CHANNELS_20MHZ.size();
                uint8_t current_ch = CHANNELS_20MHZ[cur_idx];
                uint8_t next_ch = CHANNELS_20MHZ[next];

                bool cross_band = ((current_ch <= 14) != (next_ch <= 14));
                uint64_t guard_us = cross_band ? 150000ULL : 25000ULL;

                SyncAirFrame frame;
                frame.target_idx = static_cast<uint8_t>(next);
                frame.activate_tsf = radio->ReadTsf() + guard_us;

                // Envoi répété 3 fois pour garantir la réception sans ACK matériel en broadcast
                for (int i = 0; i < 3; ++i) {
                    radio->send_packet(reinterpret_cast<const uint8_t*>(&frame), sizeof(frame));
                    std::this_thread::sleep_for(std::chrono::milliseconds(2));
                }

                while (radio->ReadTsf() < frame.activate_tsf) {
                    std::this_thread::sleep_for(std::chrono::microseconds(500));
                }

                radio->FastRetune(next_ch);
                cur_idx = next;
            }
        }

        // 3. Watchdog anti-perte de lien (2 secondes sans réception -> saut de secours)
        if (now_ms() - last_rx_ms.load() > 2000) {
            size_t rescue = (cur_idx + 1) % CHANNELS_20MHZ.size();
            radio->FastRetune(CHANNELS_20MHZ[rescue]);
            cur_idx = rescue;
            last_rx_ms = now_ms();
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    radio->Stop();
    if (rx_thread.joinable()) rx_thread.join();
    radio.reset();
    libusb_release_interface(handle, 0);
    libusb_close(handle);
    libusb_exit(ctx);
    return 0;
}

