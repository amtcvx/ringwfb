/*
g++ -std=c++20 -O3 -march=native fhss_node.cpp -I../devourer/src ../devourer/build/libdevourer.a $(pkg-config --cflags --libs libusb-1.0) -lpthread -o fhss_node

./fhss_node rx 5600 1>/dev/null

gst-launch-1.0 udpsrc port=5600 caps="application/x-rtp,media=video,clock-rate=90000,encoding-name=H265,payload=96" ! \
  rtpjitterbuffer latency=40 drop-on-latency=true ! rtph265depay ! h265parse ! avdec_h265 ! autovideosink sync=false

./fhss_node tx 5600 1>/dev/null

gst-launch-1.0 videotestsrc is-live=true ! video/x-raw,format=I420,width=1280,height=720,framerate=30/1 ! \
  x265enc tune=zerolatency speed-preset=superfast bitrate=2500 key-int-max=30 \
  option-string="open-gop=0:scenecut=0:bframes=0:repeat-headers=1:vbv-maxrate=2500:vbv-bufsize=300:slices=4" ! \
  rtph265pay config-interval=1 mtu=1400 ! udpsink host=127.0.0.1 port=5600 sync=false async=false

*/

#include <iostream>
#include <iomanip>
#include <vector>
#include <cstring>
#include <csignal>
#include <atomic>
#include <mutex>
#include <thread>
#include <chrono>
#include <algorithm>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>
#include <libusb.h>

#include "logger.h"
#include "WiFiDriver.h"
#include "RxPacket.h"
#include "TxMode.h"

std::atomic<bool> running{true};
IRadio* g_radio = nullptr;

void sig_handler(int) {
    running = false;
    if (g_radio) {
        g_radio->StopRxLoop();
    }
}

enum PacketType : uint8_t {
    PKT_HEARTBEAT = 0x01,
    PKT_VIDEO_RTP = 0x02
};

// Radiotap rate-less TX_FLAGS (10B) + 802.11 Probe-Request (24B) + Grille FHSS absolue (12B)
struct __attribute__((packed)) FhssHeader {
    uint8_t  rt[10]        = {0x00, 0x00, 0x0a, 0x00, 0x00, 0x80, 0x00, 0x00, 0x08, 0x00};

    uint8_t  fc[2]         = {0x40, 0x00};
    uint16_t duration      = 0;
    uint8_t  addr1[6]      = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    uint8_t  addr2[6]      = {0x57, 0x42, 0x75, 0x05, 0xD6, 0x00};
    uint8_t  addr3[6]      = {0x57, 0x42, 0x75, 0x05, 0xD6, 0x00};
    uint16_t seq_ctrl      = 0;

    uint16_t magic         = 0x4648;      // "FH"
    uint8_t  pkt_type      = PKT_HEARTBEAT;
    uint8_t  reserved      = 0;
    uint32_t slot_id       = 0;           // Numéro de créneau absolu depuis le démarrage TX
    uint16_t offset_ms     = 0;           // Millisecondes écoulées dans ce slot_id
    uint16_t global_seq    = 0;           // Compteur de séquence pour calcul de perte (%)
};

inline int64_t now_us() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

libusb_device_handle* open_asus_ac56(libusb_context* ctx) {
    libusb_device** list;
    ssize_t cnt = libusb_get_device_list(ctx, &list);
    libusb_device_handle* handle = nullptr;

    for (ssize_t i = 0; i < cnt; ++i) {
        libusb_device_descriptor desc;
        if (libusb_get_device_descriptor(list[i], &desc) == 0 &&
            desc.idVendor == 0x0b05 && desc.idProduct == 0x17d2) {
            if (libusb_open(list[i], &handle) == 0) {
                if (libusb_kernel_driver_active(handle, 0) == 1)
                    libusb_detach_kernel_driver(handle, 0);
                libusb_claim_interface(handle, 0);
            }
            break;
        }
    }
    libusb_free_device_list(list, 1);
    return handle;
}

int main(int argc, char* argv[]) {
    if (argc < 3) {
        std::cerr << "Usage: " << argv[0] << " <tx|rx> <udp_port>\n";
        return 1;
    }

    std::string mode = argv[1];
    int udp_port = std::stoi(argv[2]);

    std::signal(SIGINT, sig_handler);
    std::signal(SIGTERM, sig_handler);

    libusb_context* ctx = nullptr;
    libusb_init(&ctx);

    libusb_device_handle* handle = open_asus_ac56(ctx);
    if (!handle) {
        std::cerr << "Erreur: Dongle 0b05:17d2 introuvable sur ce PC.\n";
        libusb_exit(ctx);
        return 1;
    }

    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(udp_port);

    {
        Logger_t logger = std::make_shared<Logger>();
        logger->set_level(Logger::Level::Warn);
        WiFiDriver driver(logger);
        auto radio = driver.CreateRadio(handle);
        g_radio = radio.get();

        // Tous les 38 canaux 20 MHz (25 en 5 GHz + 13 en 2.4 GHz)
        // Note : on répète le canal de transition inter-bande (144 et 1) 8 fois dans la grille
        // de 40 ms afin que chaque slot_id ait une durée STRICTEMENT CONSTANTE (40 ms) !
        // Ainsi slot_id = (t - t0) / 40ms est une division exacte sans dérive possible.
        const std::vector<uint8_t> hop_table = {
            // Bloc 5 GHz (25 canaux)
            36, 149, 100, 52, 165, 116, 40, 132, 153, 56, 104, 157, 44,
            120, 136, 60, 161, 108, 48, 124, 140, 64, 112, 128, 144,
            // Transition 5 GHz -> 2.4 GHz : 8 slots de 40 ms = 320 ms alloués au canal 1 (IQK)
            1, 1, 1, 1, 1, 1, 1, 1,
            // Bloc 2.4 GHz (12 autres canaux)
            7, 13, 4, 10, 2, 8, 5, 11, 3, 9, 12, 6,
            // Transition 2.4 GHz -> 5 GHz : 8 slots de 40 ms = 320 ms alloués au canal 36 (IQK + Synchro)
            36, 36, 36, 36, 36, 36, 36, 36
        };
        constexpr int64_t SLOT_US = 40000; // Grille fixe de 40 ms par slot_id

        if (mode == "tx") {
            // ==================== PC 1 : ÉMETTEUR ====================
            addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            bind(sock, (sockaddr*)&addr, sizeof(addr));

            timeval tv{0, 2000};
            setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

            std::mutex usb_mutex;
            std::atomic<uint32_t> current_slot{0};
            std::atomic<uint8_t>  current_ch{hop_table[0]};
            std::atomic<uint16_t> seq_counter{0};

            radio->InitWrite(SelectedChannel{hop_table[0], 0, CHANNEL_WIDTH_20});
            radio->SetCcaMode(true);

            devourer::TxMode tx_mode;
            tx_mode.mode   = devourer::TxMode::Mode::HT;
            tx_mode.ht_mcs = 3;
            tx_mode.bw_mhz = 20;
            tx_mode.sgi    = true;
            tx_mode.stbc   = true;
            radio->SetTxMode(tx_mode);

            std::thread usb_pump([&]() {
                while (running) {
                    timeval utv{0, 50000};
                    libusb_handle_events_timeout_completed(ctx, &utv, nullptr);
                }
            });

            const int64_t t0_us = now_us();

            std::thread tx_stats_printer([&]() {
                while (running) {
                    auto ts = radio->GetTxStats();
                    std::cerr << "\r[TX] CH: " << std::setw(3) << static_cast<int>(current_ch.load())
                              << " | Slot: " << std::setw(6) << current_slot.load()
                              << " | Envoyés: " << std::setw(6) << ts.submitted
                              << " | Échecs: " << std::setw(4) << ts.failed << "   " << std::flush;
                    for (int i = 0; i < 20 && running; ++i)
                        std::this_thread::sleep_for(std::chrono::milliseconds(50));
                }
                std::cerr << "\n";
            });

            std::thread hopper([&]() {
                FhssHeader hb_hdr;
                hb_hdr.pkt_type = PKT_HEARTBEAT;
                uint32_t last_slot = 0;
                uint8_t  last_ch   = hop_table[0];

                while (running) {
                    int64_t elapsed_total = now_us() - t0_us;
                    uint32_t slot = static_cast<uint32_t>(elapsed_total / SLOT_US);
                    if (slot != last_slot) {
                        uint8_t next_ch = hop_table[slot % hop_table.size()];
                        std::lock_guard<std::mutex> lock(usb_mutex);
                        if (next_ch != last_ch) {
                            radio->FastRetune(next_ch, true);
                            last_ch = next_ch;
                            current_ch.store(next_ch);
                        }
                        last_slot = slot;
                        current_slot.store(slot);

                        hb_hdr.slot_id    = slot;
                        hb_hdr.offset_ms  = static_cast<uint16_t>((now_us() - (t0_us + slot * SLOT_US)) / 1000);
                        hb_hdr.global_seq = seq_counter.fetch_add(1);
                        radio->send_packet(reinterpret_cast<uint8_t*>(&hb_hdr), sizeof(FhssHeader));
                    }
                    std::this_thread::sleep_for(std::chrono::microseconds(500));
                }
            });

            std::vector<uint8_t> buf(2048);
            FhssHeader hdr;

            while (running) {
                ssize_t rtp_len = recv(sock, buf.data() + sizeof(FhssHeader), 1500, 0);
                if (!running) break;

                std::lock_guard<std::mutex> lock(usb_mutex);
                int64_t t = now_us();
                uint32_t slot = static_cast<uint32_t>((t - t0_us) / SLOT_US);
                int64_t off_ms = std::max<int64_t>(0, (t - (t0_us + slot * SLOT_US)) / 1000);

                hdr.pkt_type   = (rtp_len > 0) ? PKT_VIDEO_RTP : PKT_HEARTBEAT;
                hdr.slot_id    = slot;
                hdr.offset_ms  = static_cast<uint16_t>(off_ms);
                hdr.global_seq = seq_counter.fetch_add(1);

                std::memcpy(buf.data(), &hdr, sizeof(FhssHeader));
                size_t total_len = sizeof(FhssHeader) + (rtp_len > 0 ? rtp_len : 0);
                radio->send_packet(buf.data(), total_len);
            }
            hopper.join();
            tx_stats_printer.join();
            usb_pump.join();

        } else if (mode == "rx") {
            // ==================== PC 2 : RÉCEPTEUR ====================
            inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);

            std::atomic<bool> rx_ready{false};
            std::atomic<bool> locked{false};
            std::atomic<uint8_t> current_ch{hop_table[0]};
            std::atomic<int64_t> last_rx_us{0};
            std::atomic<int64_t> est_tx_t0_us{0}; // Origine temporelle reconstituée de l'émetteur

            std::atomic<uint64_t> stats_raw_pkts{0};
            std::atomic<uint64_t> stats_rx_pkts{0};
            std::atomic<uint64_t> stats_lost_pkts{0};
            std::atomic<uint64_t> stats_video_bytes{0};
            std::atomic<uint64_t> stats_rssi_a_sum{0};
            std::atomic<uint64_t> stats_rssi_b_sum{0};
            std::atomic<uint64_t> stats_phy_cnt{0};

            bool has_last_seq = false;
            uint16_t last_seq = 0;

            auto on_packet = [&](const Packet& pkt) {
                rx_ready.store(true);
                if (pkt.RxAtrib.pkt_rpt_type != RX_PACKET_TYPE::NORMAL_RX)
                    return;
                stats_raw_pkts.fetch_add(1);

                const size_t fcs_len = pkt.RxAtrib.fcs_present ? 4 : 0;
                const size_t rx_hdr_len = 24 + 12; // 802.11 (24B) + FHSS (12B)

                if (pkt.Data.size() >= rx_hdr_len + fcs_len && !pkt.RxAtrib.crc_err) {
                    uint16_t magic = 0;
                    std::memcpy(&magic, pkt.Data.data() + 24, sizeof(uint16_t));
                    if (magic == 0x4648) {
                        uint8_t  pkt_type  = pkt.Data[26];
                        uint32_t tx_slot   = 0;
                        uint16_t tx_off_ms = 0;
                        uint16_t seq       = 0;
                        std::memcpy(&tx_slot,   pkt.Data.data() + 28, sizeof(uint32_t));
                        std::memcpy(&tx_off_ms, pkt.Data.data() + 32, sizeof(uint16_t));
                        std::memcpy(&seq,       pkt.Data.data() + 34, sizeof(uint16_t));

                        if (has_last_seq) {
                            uint16_t delta = static_cast<uint16_t>(seq - last_seq);
                            if (delta > 1 && delta < 3000) {
                                stats_lost_pkts.fetch_add(delta - 1);
                            }
                        }
                        last_seq = seq;
                        has_last_seq = true;
                        stats_rx_pkts.fetch_add(1);

                        if (pkt.RxAtrib.physt) {
                            stats_rssi_a_sum.fetch_add(pkt.RxAtrib.rssi[0]);
                            stats_rssi_b_sum.fetch_add(pkt.RxAtrib.rssi[1]);
                            stats_phy_cnt.fetch_add(1);
                        }

                        // Calcule l'origine t0 exacte de l'émetteur sans aucune dérive cumulée
                        int64_t t = now_us();
                        int64_t sample_t0 = t - (static_cast<int64_t>(tx_slot) * SLOT_US +
                                                 static_cast<int64_t>(tx_off_ms) * 1000);
                        if (!locked.load()) {
                            est_tx_t0_us.store(sample_t0);
                        } else {
                            // Lissage doux (7/8 ancien + 1/8 nouveau) pour absorber la gigue USB
                            int64_t cur_t0 = est_tx_t0_us.load();
                            est_tx_t0_us.store(cur_t0 + (sample_t0 - cur_t0) / 8);
                        }
                        last_rx_us.store(t);
                        locked.store(true);

                        size_t valid_len = pkt.Data.size() - fcs_len;
                        if (pkt_type == PKT_VIDEO_RTP && valid_len > rx_hdr_len) {
                            size_t payload_len = valid_len - rx_hdr_len;
                            stats_video_bytes.fetch_add(payload_len);
                            sendto(sock, pkt.Data.data() + rx_hdr_len, payload_len,
                                   0, (sockaddr*)&addr, sizeof(addr));
                        }
                    }
                }
            };

            std::thread rx_hopper([&]() {
                while (running && !rx_ready.load()) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                }
                uint8_t active_ch = hop_table[0];

                while (running) {
                    int64_t t = now_us();
                    if (locked.load()) {
                        // Décrochage uniquement après 1,2 seconde sans aucun paquet
                        if ((t - last_rx_us.load()) > 1200000) {
                            locked.store(false);
                            has_last_seq = false;
                            if (active_ch != hop_table[0]) {
                                radio->FastRetune(hop_table[0], true);
                                active_ch = hop_table[0];
                                current_ch.store(active_ch);
                            }
                        } else {
                            int64_t elapsed = std::max<int64_t>(0, t - est_tx_t0_us.load());
                            uint32_t target_slot = static_cast<uint32_t>(elapsed / SLOT_US);
                            uint8_t target_ch = hop_table[target_slot % hop_table.size()];

                            if (target_ch != active_ch) {
                                radio->FastRetune(target_ch, true);
                                active_ch = target_ch;
                                current_ch.store(active_ch);
                            }
                        }
                    }
                    std::this_thread::sleep_for(std::chrono::microseconds(500));
                }
            });

            std::thread stats_printer([&]() {
                while (running) {
                    uint64_t raw     = stats_raw_pkts.exchange(0);
                    uint64_t rx      = stats_rx_pkts.exchange(0);
                    uint64_t lost    = stats_lost_pkts.exchange(0);
                    uint64_t bytes   = stats_video_bytes.exchange(0);
                    uint64_t rssi_a  = stats_rssi_a_sum.exchange(0);
                    uint64_t rssi_b  = stats_rssi_b_sum.exchange(0);
                    uint64_t phy_cnt = stats_phy_cnt.exchange(0);

                    uint64_t total = rx + lost;
                    double loss_pct = (total > 0) ? (100.0 * lost / total) : (locked.load() ? 0.0 : 100.0);
                    int avg_a = (phy_cnt > 0) ? static_cast<int>(rssi_a / phy_cnt) : 0;
                    int avg_b = (phy_cnt > 0) ? static_cast<int>(rssi_b / phy_cnt) : 0;
                    double kbps = (bytes * 8.0) / 1000.0;

                    std::cerr << "\r[" << (locked.load() ? "LOCKED" : "SCAN  ") << "] "
                              << "CH: " << std::setw(3) << static_cast<int>(current_ch.load()) << " | "
                              << "RX: " << std::setw(4) << rx << "/" << std::setw(4) << raw << " | "
                              << "Perte: " << std::fixed << std::setprecision(1) << std::setw(5) << loss_pct << "% | "
                              << "RSSI A/B: " << std::setw(3) << avg_a << "/" << std::setw(3) << avg_b << " | "
                              << "Video: " << std::setprecision(0) << std::setw(4) << kbps << " kbps   "
                              << std::flush;

                    for (int i = 0; i < 20 && running; ++i)
                        std::this_thread::sleep_for(std::chrono::milliseconds(50));
                }
                std::cerr << "\n";
            });

            radio->Init(on_packet, SelectedChannel{hop_table[0], 0, CHANNEL_WIDTH_20});

            rx_hopper.join();
            stats_printer.join();
        }

        g_radio = nullptr;
        radio->Stop();
    }

    close(sock);
    libusb_release_interface(handle, 0);
    libusb_close(handle);
    libusb_exit(ctx);
    std::cerr << "Arrêt propre terminé.\n";
    return 0;
}


