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

struct __attribute__((packed)) FhssHeader {
    // --- Radiotap Header (11 octets) : 20 MHz + Short GI (400ns) + STBC (2 antennes) ---
    uint8_t  rt_version = 0;
    uint8_t  rt_pad     = 0;
    uint16_t rt_len     = 11;
    uint32_t rt_present = 0x00080000;  // Bit 19 : IEEE80211_RADIOTAP_MCS
    uint8_t  mcs_known  = 0x27;        // BW (0x01) + MCS (0x02) + GI (0x04) + STBC (0x20)
    uint8_t  mcs_flags  = 0x14;        // 20 MHz (0x00) + Short GI (0x04) + 1 flux STBC (0x10)
    uint8_t  mcs_index  = 3;           // MCS 3 (1 flux sur les 2 antennes, 28.9 Mbps bruts)

    // --- IEEE 802.11 Data Header (24 octets) ---
    uint8_t  fc[2]      = {0x08, 0x00};
    uint16_t duration   = 0;
    uint8_t  addr1[6]   = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    uint8_t  addr2[6]   = {0x12, 0x34, 0x56, 0x78, 0x9A, 0xBC};
    uint8_t  addr3[6]   = {0x12, 0x34, 0x56, 0x78, 0x9A, 0xBC};
    uint16_t seq_ctrl   = 0;

    // --- En-tête FHSS & Heartbeat (8 octets) ---
    uint16_t magic      = 0x4648;      // "FH"
    uint8_t  pkt_type   = PKT_HEARTBEAT;
    uint8_t  hop_idx    = 0;
    uint16_t elapsed_us = 0;
    uint16_t global_seq = 0;
};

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

        // Table complète des 38 canaux 20 MHz (2.4 GHz + 5 GHz) entrelacés
        const std::vector<uint8_t> hop_table = {
            36,  1,  149, 7,  100, 13, 52,  4,  165, 10,
            116, 2,  40,  8,  132, 5,  153, 11, 56,  3,
            104, 9,  157, 12, 44,  6,  120, 136, 60, 161,
            108, 48, 124, 140, 64, 112, 128, 144
        };
        const int HOP_INTERVAL_MS = 20;

        if (mode == "tx") {
            // ==================== PC 1 : ÉMETTEUR ====================
            addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            bind(sock, (sockaddr*)&addr, sizeof(addr));

            timeval tv{0, 5000};
            setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

            std::mutex usb_mutex;
            std::atomic<uint8_t> current_hop{0};
            std::atomic<uint16_t> seq_counter{0};
            auto slot_start = std::chrono::steady_clock::now();

            radio->InitWrite(SelectedChannel{hop_table[0], 0, CHANNEL_WIDTH_20});
            radio->SetCcaMode(true);
            std::cerr << "[TX] Prêt. Saut FHSS actif sur 38 canaux 20 MHz (STBC + SGI).\n";

            std::thread hopper([&]() {
                FhssHeader hb_hdr;
                hb_hdr.pkt_type = PKT_HEARTBEAT;
                while (running) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(HOP_INTERVAL_MS));
                    if (!running) break;
                    uint8_t next = (current_hop + 1) % hop_table.size();

                    std::lock_guard<std::mutex> lock(usb_mutex);
                    radio->FastRetune(hop_table[next], true);
                    slot_start = std::chrono::steady_clock::now();
                    current_hop = next;

                    hb_hdr.hop_idx = next;
                    hb_hdr.elapsed_us = 0;
                    hb_hdr.global_seq = seq_counter.fetch_add(1);
                    radio->send_packet(reinterpret_cast<uint8_t*>(&hb_hdr), sizeof(FhssHeader));
                }
            });

            std::vector<uint8_t> buf(2048);
            FhssHeader hdr;

            while (running) {
                ssize_t rtp_len = recv(sock, buf.data() + sizeof(FhssHeader), 1500, 0);
                if (!running) break;

                std::lock_guard<std::mutex> lock(usb_mutex);
                auto now = std::chrono::steady_clock::now();
                auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(now - slot_start).count();

                hdr.pkt_type = (rtp_len > 0) ? PKT_VIDEO_RTP : PKT_HEARTBEAT;
                hdr.hop_idx = current_hop.load();
                hdr.elapsed_us = static_cast<uint16_t>(std::min<long long>(elapsed, 65535));
                hdr.global_seq = seq_counter.fetch_add(1);

                std::memcpy(buf.data(), &hdr, sizeof(FhssHeader));
                size_t total_len = sizeof(FhssHeader) + (rtp_len > 0 ? rtp_len : 0);
                radio->send_packet(buf.data(), total_len);
            }
            hopper.join();
        } else if (mode == "rx") {
            // ==================== PC 2 : RÉCEPTEUR ====================
            inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);

            std::atomic<bool> locked{false};
            std::atomic<uint8_t> current_hop{0};
            std::atomic<int64_t> last_rx_us{0};
            std::atomic<int64_t> next_hop_us{0};

            std::atomic<uint64_t> stats_rx_pkts{0};
            std::atomic<uint64_t> stats_lost_pkts{0};
            std::atomic<uint64_t> stats_video_bytes{0};
            std::atomic<uint64_t> stats_rssi_a_sum{0};
            std::atomic<uint64_t> stats_rssi_b_sum{0};
            std::atomic<uint64_t> stats_phy_cnt{0};

            bool has_last_seq = false;
            uint16_t last_seq = 0;

            auto now_us = []() -> int64_t {
                return std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count();
            };

            auto on_packet = [&](const Packet& pkt) {
                const size_t fcs_len = pkt.RxAtrib.fcs_present ? 4 : 0;
                const size_t rx_hdr_len = 24 + 8;

                if (pkt.Data.size() >= rx_hdr_len + fcs_len && !pkt.RxAtrib.crc_err) {
                    uint16_t magic = 0;
                    std::memcpy(&magic, pkt.Data.data() + 24, sizeof(uint16_t));
                    if (magic == 0x4648) {
                        uint8_t pkt_type = pkt.Data[26];
                        uint8_t tx_hop   = pkt.Data[27];
                        uint16_t tx_elapsed_us = 0;
                        uint16_t seq = 0;
                        std::memcpy(&tx_elapsed_us, pkt.Data.data() + 28, sizeof(uint16_t));
                        std::memcpy(&seq, pkt.Data.data() + 30, sizeof(uint16_t));

                        if (has_last_seq) {
                            uint16_t delta = static_cast<uint16_t>(seq - last_seq);
                            if (delta > 1 && delta < 1000) {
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

                        int64_t t = now_us();
                        int remaining_us = std::max(500, (HOP_INTERVAL_MS * 1000) - static_cast<int>(tx_elapsed_us));
                        next_hop_us.store(t + remaining_us);
                        current_hop.store(tx_hop % hop_table.size());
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

            radio->InitWrite(SelectedChannel{hop_table[0], 0, CHANNEL_WIDTH_20});

            std::thread rx_hopper([&]() {
                while (running) {
                    int64_t t = now_us();
                    if (locked.load()) {
                        if ((t - last_rx_us.load()) > 160000) {
                            locked.store(false);
                            has_last_seq = false;
                            current_hop.store(0);
                            radio->FastRetune(hop_table[0], true);
                        } else if (t >= next_hop_us.load()) {
                            uint8_t next = (current_hop.load() + 1) % hop_table.size();
                            current_hop.store(next);
                            radio->FastRetune(hop_table[next], true);
                            next_hop_us.fetch_add(HOP_INTERVAL_MS * 1000);
                        }
                    }
                    std::this_thread::sleep_for(std::chrono::microseconds(500));
                }
            });

            std::thread stats_printer([&]() {
                while (running) {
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
                              << "CH: " << std::setw(3) << static_cast<int>(hop_table[current_hop.load()]) << " | "
                              << "RX: " << std::setw(4) << rx << " pkt/s | "
                              << "Perte: " << std::fixed << std::setprecision(1) << std::setw(5) << loss_pct << "% | "
                              << "RSSI A/B: " << std::setw(3) << avg_a << "/" << std::setw(3) << avg_b << " | "
                              << "Video: " << std::setprecision(0) << std::setw(4) << kbps << " kbps   "
                              << std::flush;

                    std::this_thread::sleep_for(std::chrono::seconds(1));
                }
                std::cerr << "\n";
            });

            radio->StartRxLoop(on_packet);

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

