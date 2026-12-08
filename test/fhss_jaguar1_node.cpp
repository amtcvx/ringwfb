/*
g++ -std=c++20 -O2 fhss_jaguar1_node.cpp -I../devourer/src -L../devourer/build -ldevourer $(pkg-config --cflags --libs libusb-1.0) -lpthread -o fhss_jaguar1_node

./fhss_jaguar1_node 0x20260B0517D2 110 tx

./fhss_jaguar1_node 0x20260B0517D2 110 rx

sync_trace.csv
video_trace.csv

gst-launch-1.0 \
  videotestsrc is-live=true ! \
  video/x-raw,format=I420,width=1280,height=720,framerate=30/1 ! \
  x265enc tune=zerolatency speed-preset=ultrafast bitrate=3000 key-int-max=30 \
    option-string="open-gop=0:scenecut=0:bframes=0:repeat-headers=1:vbv-maxrate=3000:vbv-bufsize=450" ! \
  rtph265pay config-interval=1 mtu=1400 ! \
  udpsink host=127.0.0.1 port=5000 sync=false async=false

gst-launch-1.0 \
  udpsrc port=5000 caps="application/x-rtp,media=video,clock-rate=90000,encoding-name=H265,payload=96" ! \
  rtpjitterbuffer latency=20 drop-on-latency=true ! \
  rtph265depay ! \
  h265parse ! \
  avdec_h265 ! \
  autovideosink sync=false

*/
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <deque>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <libusb-1.0/libusb.h>

#include "DeviceConfig.h"
#include "IRadio.h"
#include "logger.h"
#include "RxPacket.h"
#include "SelectedChannel.h"
#include "WiFiDriver.h"

namespace {

constexpr uint16_t TARGET_VID = 0x0b05; // ASUS
constexpr uint16_t TARGET_PID = 0x17d2; // USB-AC56 (RTL8812AU - jaguar1)

constexpr uint16_t VIDEO_UDP_PORT = 5000;
constexpr size_t MAX_UDP_PAYLOAD = 1460;
constexpr size_t MAX_TX_QUEUE_PACKETS = 300; // Absorbe les bascules de 480 ms sans drop

// 13 canaux 2,4 GHz + 25 canaux 5 GHz (incluant le canal 144) = 38 canaux valides
constexpr std::array<uint8_t, 13> CHANNELS_2G = {
    1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13
};

constexpr std::array<uint8_t, 25> CHANNELS_5G = {
    36, 40, 44, 48, 52, 56, 60, 64,
    100, 104, 108, 112, 116, 120, 124, 128, 132, 136, 140, 144,
    149, 153, 157, 161, 165
};

constexpr uint32_t INTER_BAND_DWELL_MS = 580;

constexpr std::array<uint8_t, 4> HB_MAGIC = {'O', 'I', 'P', 'C'};
constexpr uint8_t HB_VERSION = 1;
constexpr uint8_t PKT_TYPE_HEARTBEAT = 0x01;
constexpr uint8_t PKT_TYPE_VIDEO_UDP = 0x02;

#pragma pack(push, 1)
struct FrameHeader {
    std::array<uint8_t, 4> magic;
    uint8_t version;
    uint8_t type;
};

struct HeartbeatPayload {
    FrameHeader hdr;
    uint8_t current_hop_idx;
    uint16_t slot_offset_ms; // Instant exact d'émission dans le créneau TX (ms)
    uint32_t seq_num;
    uint32_t tx_tsf_low_us;
    int8_t reported_rssi;
    int8_t reported_snr;
    int8_t thermal_delta;
};

struct VideoChunkHeader {
    FrameHeader hdr;
    uint32_t video_seq;
    uint16_t payload_len;
};

// MCS 6 (64-QAM 3/4, ~65 Mbps PHY) + 20 MHz + SGI (400 ns) + STBC 1-stream
struct RadiotapTxStbcSgi {
    uint8_t it_version = 0;
    uint8_t it_pad = 0;
    uint16_t it_len = sizeof(RadiotapTxStbcSgi);
    uint32_t it_present = (1u << 19); // IEEE80211_RADIOTAP_MCS
    uint8_t mcs_known = 0x01 | 0x02 | 0x04 | 0x20; // BW | MCS | GI | STBC
    uint8_t mcs_flags = 0x00 | 0x04 | (1u << 5);   // 20 MHz | SGI (400 ns) | STBC 1-stream
    uint8_t mcs_index = 6;                         // HT MCS6
};

struct Ieee80211Hdr {
    uint16_t frame_control = 0x0008; // Data
    uint16_t duration = 0;
    std::array<uint8_t, 6> addr1 = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    std::array<uint8_t, 6> addr2 = {0x57, 0x42, 0x75, 0x05, 0xD6, 0x01};
    std::array<uint8_t, 6> addr3 = {0x57, 0x42, 0x75, 0x05, 0xD6, 0x00};
    uint16_t seq_ctrl = 0;
};
#pragma pack(pop)
struct ChannelStats {
    uint64_t rx_packets = 0;
    uint64_t rx_corrupted = 0;
    uint64_t missed_seq = 0;
    uint32_t last_seq = 0;
    bool has_seq = false;
    int64_t rssi_sum = 0;
    int64_t snr_sum = 0;
    bool blacklisted = false;

    double avg_rssi() const {
        return rx_packets > 0 ? static_cast<double>(rssi_sum) / rx_packets : -100.0;
    }
    double avg_snr() const {
        return rx_packets > 0 ? static_cast<double>(snr_sum) / rx_packets : 0.0;
    }
    double per() const {
        uint64_t total = rx_packets + missed_seq + rx_corrupted;
        return total > 0 ? static_cast<double>(missed_seq + rx_corrupted) / total : 0.0;
    }
};

std::atomic<bool> g_running{true};

void signal_handler(int) {
    g_running.store(false, std::memory_order_relaxed);
}

bool is_5ghz(uint8_t ch) {
    return ch >= 36;
}

std::array<uint8_t, 38> build_band_grouped_sequence(uint64_t seed) {
    std::array<uint8_t, 13> pool_2g = CHANNELS_2G;
    std::array<uint8_t, 25> pool_5g = CHANNELS_5G;

    std::mt19937_64 rng(seed);
    std::shuffle(pool_2g.begin(), pool_2g.end(), rng);
    std::shuffle(pool_5g.begin(), pool_5g.end(), rng);

    std::array<uint8_t, 38> seq{};
    size_t out = 0, i5 = 0, i2 = 0;

    constexpr std::array<size_t, 3> blocks_5g = {9, 8, 8};
    constexpr std::array<size_t, 3> blocks_2g = {5, 4, 4};

    for (size_t b = 0; b < 3; ++b) {
        for (size_t k = 0; k < blocks_5g[b] && i5 < pool_5g.size(); ++k) {
            seq[out++] = pool_5g[i5++];
        }
        for (size_t k = 0; k < blocks_2g[b] && i2 < pool_2g.size(); ++k) {
            seq[out++] = pool_2g[i2++];
        }
    }
    return seq;
}

} // namespace

int main(int argc, char* argv[]) {
    std::signal(SIGINT, signal_handler);
    std::signal(SIGTERM, signal_handler);

    // Défaut recommandé : intra_dwell_ms = 110 ms
    uint64_t hop_seed = (argc > 1) ? std::stoull(argv[1], nullptr, 0) : 0x20260B0517D2ULL;
    uint32_t intra_dwell_ms = (argc > 2) ? static_cast<uint32_t>(std::stoul(argv[2])) : 110;
    bool master_tx_mode = (argc > 3 && std::string(argv[3]) == "tx");
    uint16_t udp_port = (argc > 4) ? static_cast<uint16_t>(std::stoul(argv[4])) : VIDEO_UDP_PORT;

    auto hop_sequence = build_band_grouped_sequence(hop_seed);

    int udp_sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (udp_sock < 0) {
        std::cerr << "[ERREUR] Impossible de créer le socket UDP.\n";
        return 1;
    }

    sockaddr_in udp_addr{};
    udp_addr.sin_family = AF_INET;
    udp_addr.sin_port = htons(udp_port);

    if (master_tx_mode) {
        udp_addr.sin_addr.s_addr = htonl(INADDR_ANY);
        if (bind(udp_sock, reinterpret_cast<sockaddr*>(&udp_addr), sizeof(udp_addr)) < 0) {
            std::cerr << "[ERREUR] Échec du bind UDP sur le port " << udp_port << ".\n";
            close(udp_sock);
            return 1;
        }
        int rcvbuf = 1024 * 1024;
        setsockopt(udp_sock, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
    } else {
        inet_pton(AF_INET, "127.0.0.1", &udp_addr.sin_addr);
    }

    libusb_context* usb_ctx = nullptr;
    if (libusb_init(&usb_ctx) < 0) {
        std::cerr << "[ERREUR] Échec de libusb_init.\n";
        close(udp_sock);
        return 1;
    }

    libusb_device_handle* handle = libusb_open_device_with_vid_pid(usb_ctx, TARGET_VID, TARGET_PID);
    if (!handle) {
        std::cerr << "[ERREUR] Périphérique 0b05:17d2 introuvable.\n";
        libusb_exit(usb_ctx);
        close(udp_sock);
        return 1;
    }
    if (libusb_kernel_driver_active(handle, 0) == 1) {
        libusb_detach_kernel_driver(handle, 0);
    }
    if (libusb_claim_interface(handle, 0) < 0) {
        std::cerr << "[ERREUR] Impossible de réclamer l'interface USB 0.\n";
        libusb_close(handle);
        libusb_exit(usb_ctx);
        close(udp_sock);
        return 1;
    }

    auto logger = std::make_shared<Logger>();
    logger->set_level(Logger::Level::Warn);

    devourer::DeviceConfig cfg;
    cfg.rx.keep_corrupted = true;
    cfg.rx.urbs = 8;
    cfg.rx.urb_bytes = 8192;
    cfg.tuning.disable_cca = true;

    WiFiDriver driver(logger);
    auto radio = driver.CreateRadio(handle, usb_ctx, nullptr, cfg);
    if (!radio) {
        std::cerr << "[ERREUR] CreateRadio() a échoué pour 0b05:17d2.\n";
        libusb_release_interface(handle, 0);
        libusb_close(handle);
        libusb_exit(usb_ctx);
        close(udp_sock);
        return 1;
    }

    auto tx_caps = radio->GetTxCaps();
    auto adapter_caps = radio->GetAdapterCaps();
    std::cout << "Radio détectée : " << adapter_caps.chip_name
              << " | STBC_OK=" << tx_caps.stbc_ok
              << " | Pont UDP port=" << udp_port << "\n";

    auto t0_epoch = std::chrono::steady_clock::now();
    auto now_us = [&]() -> uint64_t {
        return std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - t0_epoch).count();
    };

    std::mutex video_q_mtx;
    std::deque<std::vector<uint8_t>> video_tx_queue;
    std::atomic<uint64_t> video_tx_pkts{0};
    std::atomic<uint64_t> video_tx_bytes{0};
    std::atomic<uint64_t> video_rx_pkts{0};
    std::atomic<uint64_t> video_rx_bytes{0};
    std::atomic<uint64_t> video_lost_pkts{0};
    std::atomic<uint64_t> video_dropped_pkts{0};
    std::atomic<uint64_t> video_dropped_bytes{0};
    uint32_t last_rx_vid_seq = 0;
    bool has_rx_vid_seq = false;

    std::thread udp_rx_thread([&]() {
        if (!master_tx_mode) return;
        std::vector<uint8_t> buf(2048);
        timeval tv{.tv_sec = 0, .tv_usec = 50000};
        setsockopt(udp_sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

        while (g_running.load(std::memory_order_relaxed)) {
            ssize_t n = recv(udp_sock, buf.data(), buf.size(), 0);
            if (n > 0 && static_cast<size_t>(n) <= MAX_UDP_PAYLOAD) {
                std::lock_guard<std::mutex> lock(video_q_mtx);
                if (video_tx_queue.size() >= MAX_TX_QUEUE_PACKETS) {
                    size_t dropped_sz = video_tx_queue.front().size();
                    video_tx_queue.pop_front();
                    video_dropped_pkts.fetch_add(1, std::memory_order_relaxed);
                    video_dropped_bytes.fetch_add(dropped_sz, std::memory_order_relaxed);
                }
                video_tx_queue.emplace_back(buf.begin(), buf.begin() + n);
            }
        }
    });

    std::mutex stats_mtx;
    std::array<ChannelStats, 38> channel_stats{};
    std::atomic<uint8_t> current_hop_idx{0};
    std::atomic<uint64_t> heartbeat_rx_count{0};
    std::atomic<int32_t> last_tsf_delta_us{0};
    std::atomic<int8_t> last_rx_rssi{-100};
    std::atomic<int8_t> last_rx_snr{0};
    std::atomic<int8_t> cached_thermal_delta{0};

    std::atomic<bool> is_locked{master_tx_mode};
    std::atomic<bool> force_wakeup_now{false};
    std::atomic<uint64_t> last_slot_start_us{now_us()};
    std::atomic<uint32_t> active_slot_dwell_ms{intra_dwell_ms};
    std::atomic<int64_t> phase_correction_us{0};

    uint8_t active_channel = hop_sequence[0];
    SelectedChannel init_ch{};
    init_ch.Channel = active_channel;
    init_ch.ChannelOffset = 0;
    init_ch.ChannelWidth = CHANNEL_WIDTH_20;

    radio->InitWrite(init_ch);
    radio->SetCcaMode(true);
    auto rx_callback = [&](const Packet& pkt) {
        uint64_t rx_arrival_us = now_us();
        uint8_t idx = current_hop_idx.load(std::memory_order_relaxed);

        int8_t rssi_dbm = static_cast<int8_t>(pkt.RxAtrib.rssi[0]) - 100;
        int8_t snr_db = pkt.RxAtrib.snr[0];

        {
            std::lock_guard<std::mutex> lock(stats_mtx);
            auto& st = channel_stats[idx];
            if (pkt.RxAtrib.crc_err) {
                st.rx_corrupted++;
                return;
            }
            st.rx_packets++;
            st.rssi_sum += rssi_dbm;
            st.snr_sum += snr_db;
        }

        last_rx_rssi.store(rssi_dbm, std::memory_order_relaxed);
        last_rx_snr.store(snr_db, std::memory_order_relaxed);

        const size_t hdr_offset = sizeof(Ieee80211Hdr);
        if (pkt.Data.size() < hdr_offset + sizeof(FrameHeader)) return;

        const auto* fhdr = reinterpret_cast<const FrameHeader*>(pkt.Data.data() + hdr_offset);
        if (fhdr->magic != HB_MAGIC || fhdr->version != HB_VERSION) return;

        if (fhdr->type == PKT_TYPE_VIDEO_UDP) {
            if (pkt.Data.size() >= hdr_offset + sizeof(VideoChunkHeader)) {
                const auto* vhdr = reinterpret_cast<const VideoChunkHeader*>(pkt.Data.data() + hdr_offset);
                size_t available = pkt.Data.size() - (hdr_offset + sizeof(VideoChunkHeader));
                if (vhdr->payload_len > 0 && vhdr->payload_len <= available) {
                    if (has_rx_vid_seq && vhdr->video_seq > last_rx_vid_seq + 1) {
                        video_lost_pkts.fetch_add(vhdr->video_seq - last_rx_vid_seq - 1, std::memory_order_relaxed);
                    }
                    last_rx_vid_seq = vhdr->video_seq;
                    has_rx_vid_seq = true;

                    const uint8_t* rtp_ptr = pkt.Data.data() + hdr_offset + sizeof(VideoChunkHeader);
                    sendto(udp_sock, rtp_ptr, vhdr->payload_len, 0,
                           reinterpret_cast<const sockaddr*>(&udp_addr), sizeof(udp_addr));
                    video_rx_pkts.fetch_add(1, std::memory_order_relaxed);
                    video_rx_bytes.fetch_add(vhdr->payload_len, std::memory_order_relaxed);
                }
            }
            return;
        }

        if (fhdr->type == PKT_TYPE_HEARTBEAT && pkt.Data.size() >= hdr_offset + sizeof(HeartbeatPayload)) {
            const auto* hb = reinterpret_cast<const HeartbeatPayload*>(pkt.Data.data() + hdr_offset);
            heartbeat_rx_count.fetch_add(1, std::memory_order_relaxed);

            uint8_t remote_idx = hb->current_hop_idx;
            uint8_t local_idx = current_hop_idx.load(std::memory_order_relaxed);
            bool was_locked = is_locked.load(std::memory_order_relaxed);
            uint64_t offset_us = static_cast<uint64_t>(hb->slot_offset_ms) * 1000ULL;

            // Acquisition initiale (SEARCH -> LOCKED) : cale exactement le créneau sur slot_offset_ms
            if (!master_tx_mode && !was_locked && remote_idx < 38) {
                current_hop_idx.store(remote_idx, std::memory_order_relaxed);
                is_locked.store(true, std::memory_order_relaxed);
                last_slot_start_us.store(rx_arrival_us - offset_us, std::memory_order_relaxed);
                phase_correction_us.store(0, std::memory_order_relaxed);
                force_wakeup_now.store(true, std::memory_order_relaxed);
            } else if (remote_idx < 38 && (remote_idx >= local_idx || (local_idx > 30 && remote_idx < 5))) {
                current_hop_idx.store(remote_idx, std::memory_order_relaxed);
            }

            uint64_t slot_t0 = last_slot_start_us.load(std::memory_order_relaxed);
            int64_t arrival_offset_us = static_cast<int64_t>(rx_arrival_us) - static_cast<int64_t>(slot_t0);
            int64_t phase_err = was_locked ? (arrival_offset_us - static_cast<int64_t>(offset_us)) : 0;

            if (!master_tx_mode && was_locked && remote_idx == local_idx && std::abs(phase_err) < 8000) {
                int64_t step = std::clamp<int64_t>(phase_err / 2, -10000, 10000);
                phase_correction_us.store(step, std::memory_order_relaxed);
            }

            if (pkt.RxAtrib.tsfl != 0 && hb->tx_tsf_low_us != 0) {
                int32_t tsf_delta = static_cast<int32_t>(pkt.RxAtrib.tsfl - hb->tx_tsf_low_us);
                last_tsf_delta_us.store(tsf_delta, std::memory_order_relaxed);
            }

            std::lock_guard<std::mutex> lock(stats_mtx);
            auto& st = channel_stats[remote_idx < 38 ? remote_idx : idx];
            if (st.has_seq && hb->seq_num > st.last_seq + 1) {
                st.missed_seq += (hb->seq_num - st.last_seq - 1);
            }
            st.last_seq = hb->seq_num;
            st.has_seq = true;
        }
    };

    std::thread rx_thread([&]() {
        radio->StartRxLoop(rx_callback);
    });
    std::atomic<uint32_t> missed_hops{0};
    std::atomic<uint64_t> last_retune_duration_us{0};

    std::ofstream vid_trace("video_trace.csv", std::ios::out | std::ios::trunc);
    if (vid_trace.is_open()) {
        vid_trace << "timestamp_ms,state,channel,band,tx_kbps,rx_kbps,vid_tx_pkts,vid_rx_pkts,vid_lost_pkts,vid_drop_pkts,vid_loss_pct,queue_depth,rssi_dbm,snr_db\n";
    }

    std::thread stats_thread([&]() {
        uint64_t prev_tx_bytes = 0;
        uint64_t prev_rx_bytes = 0;
        auto prev_time = std::chrono::steady_clock::now();

        while (g_running.load(std::memory_order_relaxed)) {
            std::this_thread::sleep_for(std::chrono::seconds(2));
            if (!g_running.load(std::memory_order_relaxed)) break;

            auto now_tp = std::chrono::steady_clock::now();
            double dt_sec = std::chrono::duration<double>(now_tp - prev_time).count();
            prev_time = now_tp;

            uint64_t cur_tx_bytes = video_tx_bytes.load(std::memory_order_relaxed);
            uint64_t cur_rx_bytes = video_rx_bytes.load(std::memory_order_relaxed);
            double tx_kbps = (dt_sec > 0.0) ? ((cur_tx_bytes - prev_tx_bytes) * 8.0 / 1000.0) / dt_sec : 0.0;
            double rx_kbps = (dt_sec > 0.0) ? ((cur_rx_bytes - prev_rx_bytes) * 8.0 / 1000.0) / dt_sec : 0.0;
            prev_tx_bytes = cur_tx_bytes;
            prev_rx_bytes = cur_rx_bytes;

            uint64_t tx_p = video_tx_pkts.load(std::memory_order_relaxed);
            uint64_t rx_p = video_rx_pkts.load(std::memory_order_relaxed);
            uint64_t lost_p = video_lost_pkts.load(std::memory_order_relaxed);
            uint64_t drop_p = video_dropped_pkts.load(std::memory_order_relaxed);

            double loss_pct = 0.0;
            if (master_tx_mode) {
                loss_pct = (tx_p + drop_p > 0) ? (100.0 * drop_p / (tx_p + drop_p)) : 0.0;
            } else {
                loss_pct = (rx_p + lost_p > 0) ? (100.0 * lost_p / (rx_p + lost_p)) : 0.0;
            }

            size_t q_depth = 0;
            {
                std::lock_guard<std::mutex> qlock(video_q_mtx);
                q_depth = video_tx_queue.size();
            }

            uint32_t blacklisted_cnt = 0;
            {
                std::lock_guard<std::mutex> lock(stats_mtx);
                for (size_t i = 0; i < 38; ++i) {
                    uint64_t obs = channel_stats[i].rx_packets +
                                   channel_stats[i].missed_seq +
                                   channel_stats[i].rx_corrupted;
                    if (obs >= 100 && channel_stats[i].per() > 0.85) {
                        channel_stats[i].blacklisted = true;
                    }
                    if (channel_stats[i].blacklisted) {
                        blacklisted_cnt++;
                    }
                }
            }

            uint8_t idx = current_hop_idx.load(std::memory_order_relaxed);
            uint8_t ch = hop_sequence[idx];
            int rssi = int(last_rx_rssi.load(std::memory_order_relaxed));
            int snr = int(last_rx_snr.load(std::memory_order_relaxed));

            if (vid_trace.is_open()) {
                uint64_t ts_ms = now_us() / 1000ULL;
                vid_trace << ts_ms << ","
                          << (is_locked.load() ? "LOCKED" : "SEARCH") << ","
                          << int(ch) << "," << (is_5ghz(ch) ? "5G" : "2.4G") << ","
                          << std::fixed << std::setprecision(1) << tx_kbps << ","
                          << std::fixed << std::setprecision(1) << rx_kbps << ","
                          << tx_p << "," << rx_p << "," << lost_p << "," << drop_p << ","
                          << std::fixed << std::setprecision(2) << loss_pct << ","
                          << q_depth << "," << rssi << "," << snr << "\n";
                vid_trace.flush();
            }

            std::cout << "\r[" << (is_locked.load() ? "LOCKED" : "SEARCH") << "]"
                      << " Ch:" << std::setw(3) << int(ch)
                      << " | TX:" << std::setw(6) << std::fixed << std::setprecision(0) << tx_kbps << "kbps"
                      << " | RX:" << std::setw(6) << std::fixed << std::setprecision(0) << rx_kbps << "kbps"
                      << " | Pertes:" << std::setw(5) << std::fixed << std::setprecision(1) << loss_pct << "%"
                      << " (Lost:" << lost_p << " Drop:" << drop_p << ")"
                      << " | SNR:" << std::setw(2) << snr << "dB"
                      << " | Excl:" << blacklisted_cnt << "/38  " << std::flush;
        }
    });
    std::array<uint8_t, sizeof(RadiotapTxStbcSgi) + sizeof(Ieee80211Hdr) + sizeof(HeartbeatPayload)> hb_frame{};
    auto* hb_rtap = reinterpret_cast<RadiotapTxStbcSgi*>(hb_frame.data());
    auto* hb_dot11 = reinterpret_cast<Ieee80211Hdr*>(hb_frame.data() + sizeof(RadiotapTxStbcSgi));
    auto* hb = reinterpret_cast<HeartbeatPayload*>(
        hb_frame.data() + sizeof(RadiotapTxStbcSgi) + sizeof(Ieee80211Hdr));

    *hb_rtap = RadiotapTxStbcSgi{};
    *hb_dot11 = Ieee80211Hdr{};
    hb->hdr.magic = HB_MAGIC;
    hb->hdr.version = HB_VERSION;
    hb->hdr.type = PKT_TYPE_HEARTBEAT;

    std::vector<uint8_t> vid_frame(sizeof(RadiotapTxStbcSgi) + sizeof(Ieee80211Hdr) + sizeof(VideoChunkHeader) + MAX_UDP_PAYLOAD);
    auto* vid_rtap = reinterpret_cast<RadiotapTxStbcSgi*>(vid_frame.data());
    auto* vid_dot11 = reinterpret_cast<Ieee80211Hdr*>(vid_frame.data() + sizeof(RadiotapTxStbcSgi));
    auto* vid_hdr = reinterpret_cast<VideoChunkHeader*>(
        vid_frame.data() + sizeof(RadiotapTxStbcSgi) + sizeof(Ieee80211Hdr));

    *vid_rtap = RadiotapTxStbcSgi{};
    *vid_dot11 = Ieee80211Hdr{};
    vid_hdr->hdr.magic = HB_MAGIC;
    vid_hdr->hdr.version = HB_VERSION;
    vid_hdr->hdr.type = PKT_TYPE_VIDEO_UDP;

    uint32_t tx_seq = 0;
    uint32_t vid_seq = 0;
    uint64_t last_hb_seen = 0;

    std::cout << "Liaison Vidéo + FHSS active | Mode=" << (master_tx_mode ? "MAITRE_TX" : "AUTO_SYNC")
              << " | IntraDwell=" << intra_dwell_ms << "ms | Traces -> video_trace.csv\n";

    // Vide la file vidéo avec lissage USB de 250 µs par paquet pour éviter toute saturation TX
    auto flush_video_queue = [&](std::chrono::steady_clock::time_point deadline) {
        if (!master_tx_mode) return;
        while (g_running.load(std::memory_order_relaxed) &&
               std::chrono::steady_clock::now() < deadline) {
            std::vector<uint8_t> rtp_pkt;
            {
                std::lock_guard<std::mutex> lock(video_q_mtx);
                if (video_tx_queue.empty()) break;
                rtp_pkt = std::move(video_tx_queue.front());
                video_tx_queue.pop_front();
            }

            vid_hdr->video_seq = ++vid_seq;
            vid_hdr->payload_len = static_cast<uint16_t>(rtp_pkt.size());
            std::memcpy(vid_frame.data() + sizeof(RadiotapTxStbcSgi) + sizeof(Ieee80211Hdr) + sizeof(VideoChunkHeader),
                        rtp_pkt.data(), rtp_pkt.size());

            vid_dot11->seq_ctrl = static_cast<uint16_t>((vid_seq & 0x0FFF) << 4);
            size_t total_len = sizeof(RadiotapTxStbcSgi) + sizeof(Ieee80211Hdr) + sizeof(VideoChunkHeader) + rtp_pkt.size();
            radio->send_packet(vid_frame.data(), total_len);
            video_tx_pkts.fetch_add(1, std::memory_order_relaxed);
            video_tx_bytes.fetch_add(rtp_pkt.size(), std::memory_order_relaxed);
            std::this_thread::sleep_for(std::chrono::microseconds(250));
        }
    };

    while (g_running.load(std::memory_order_relaxed)) {
        auto slot_start = std::chrono::steady_clock::now();
        uint64_t slot_start_us = now_us();
        last_slot_start_us.store(slot_start_us, std::memory_order_relaxed);

        uint64_t current_hb = heartbeat_rx_count.load(std::memory_order_relaxed);
        if (current_hb > last_hb_seen) {
            last_hb_seen = current_hb;
            missed_hops.store(0, std::memory_order_relaxed);
            if (!is_locked.load(std::memory_order_relaxed)) {
                is_locked.store(true, std::memory_order_relaxed);
            }
        } else if (!master_tx_mode && is_locked.load(std::memory_order_relaxed)) {
            uint32_t missed = missed_hops.fetch_add(1, std::memory_order_relaxed) + 1;
            if (missed >= 38) {
                is_locked.store(false, std::memory_order_relaxed);
                current_hop_idx.store(0, std::memory_order_relaxed);
            }
        }

        uint8_t next_idx = current_hop_idx.load(std::memory_order_relaxed);
        if (is_locked.load(std::memory_order_relaxed)) {
            next_idx = (next_idx + 1) % 38;
            std::lock_guard<std::mutex> lock(stats_mtx);
            for (int attempt = 0; attempt < 38; ++attempt) {
                if (!channel_stats[next_idx].blacklisted) break;
                next_idx = (next_idx + 1) % 38;
            }
            current_hop_idx.store(next_idx, std::memory_order_relaxed);
        }

        uint8_t target_ch = hop_sequence[next_idx];
        bool band_changed = (is_5ghz(target_ch) != is_5ghz(active_channel));
        uint32_t current_dwell = band_changed ? INTER_BAND_DWELL_MS : intra_dwell_ms;
        active_slot_dwell_ms.store(current_dwell, std::memory_order_relaxed);

        if (target_ch != active_channel) {
            uint64_t t_before = now_us();
            radio->FastRetune(target_ch, true);
            last_retune_duration_us.store(now_us() - t_before, std::memory_order_relaxed);
            active_channel = target_ch;
        }
        auto send_heartbeat = [&](uint16_t offset_ms) {
            uint32_t now_tsf_low = 0;
            try {
                now_tsf_low = static_cast<uint32_t>(radio->ReadTsf() & 0xFFFFFFFFULL);
            } catch (...) {}

            hb->current_hop_idx = next_idx;
            hb->slot_offset_ms = offset_ms;
            hb->seq_num = ++tx_seq;
            hb->tx_tsf_low_us = now_tsf_low;
            hb->reported_rssi = last_rx_rssi.load(std::memory_order_relaxed);
            hb->reported_snr = last_rx_snr.load(std::memory_order_relaxed);
            hb->thermal_delta = cached_thermal_delta.load(std::memory_order_relaxed);

            hb_dot11->seq_ctrl = static_cast<uint16_t>((tx_seq & 0x0FFF) << 4);
            radio->send_packet(hb_frame.data(), hb_frame.size());
        };

        if ((tx_seq % 50) == 0) {
            auto thermal = radio->GetThermalStatus();
            if (thermal.valid) {
                cached_thermal_delta.store(
                    static_cast<int8_t>(thermal.raw - thermal.baseline),
                    std::memory_order_relaxed);
            }
        }

        int64_t corr = phase_correction_us.exchange(0, std::memory_order_relaxed);
        auto next_wakeup = slot_start + std::chrono::milliseconds(current_dwell) + std::chrono::microseconds(corr);
        // Marge de garde de 8 ms avant chaque saut pour éviter les pertes en fin de créneau
        auto tx_deadline = next_wakeup - std::chrono::milliseconds(8);

        uint8_t prev_idx = (next_idx == 0) ? 37 : (next_idx - 1);
        uint8_t prev_ch = hop_sequence[prev_idx];
        uint8_t prev_prev_idx = (prev_idx == 0) ? 37 : (prev_idx - 1);
        bool first_hop_in_band = !band_changed && (is_5ghz(prev_ch) != is_5ghz(hop_sequence[prev_prev_idx]));

        if (master_tx_mode || is_locked.load(std::memory_order_relaxed)) {
            if (band_changed) {
                // Bascule inter-bande (580 ms) : Heartbeats à 488 ms et 512 ms puis vidéo
                std::this_thread::sleep_until(slot_start + std::chrono::milliseconds(488));
                send_heartbeat(488);
                std::this_thread::sleep_for(std::chrono::milliseconds(24));
                send_heartbeat(512);
                flush_video_queue(tx_deadline);
            } else if (first_hop_in_band) {
                // 1er saut post-bande (retune ~43 ms) : Heartbeats à 46 ms et 58 ms puis vidéo
                std::this_thread::sleep_until(slot_start + std::chrono::milliseconds(46));
                send_heartbeat(46);
                std::this_thread::sleep_for(std::chrono::milliseconds(12));
                send_heartbeat(58);
                flush_video_queue(tx_deadline);
            } else {
                // Saut intra-bande rapide : Heartbeats prioritaires à 10 ms et 22 ms puis vidéo continue
                std::this_thread::sleep_until(slot_start + std::chrono::milliseconds(10));
                send_heartbeat(10);
                std::this_thread::sleep_for(std::chrono::milliseconds(12));
                send_heartbeat(22);
                flush_video_queue(tx_deadline);
            }
        }

        while (g_running.load(std::memory_order_relaxed) &&
               std::chrono::steady_clock::now() < next_wakeup) {
            if (force_wakeup_now.exchange(false, std::memory_order_relaxed)) {
                uint64_t elapsed_us = now_us() - last_slot_start_us.load(std::memory_order_relaxed);
                uint64_t total_us = static_cast<uint64_t>(current_dwell) * 1000ULL;
                uint64_t rem_us = (total_us > elapsed_us) ? (total_us - elapsed_us) : 1000ULL;
                next_wakeup = std::chrono::steady_clock::now() + std::chrono::microseconds(rem_us);
            }
            std::this_thread::sleep_for(std::chrono::microseconds(500));
        }
    }

    std::cout << "\n\nArrêt de la liaison vidéo FHSS...\n";
    if (vid_trace.is_open()) {
        vid_trace.flush();
        vid_trace.close();
    }

    radio->StopRxLoop();
    if (rx_thread.joinable()) rx_thread.join();
    if (stats_thread.joinable()) stats_thread.join();
    if (udp_rx_thread.joinable()) udp_rx_thread.join();

    uint64_t tot_tx = video_tx_pkts.load();
    uint64_t tot_rx = video_rx_pkts.load();
    uint64_t tot_lost = video_lost_pkts.load();
    uint64_t tot_drop = video_dropped_pkts.load();
    std::cout << "=== Bilan Vidéo Global ===\n"
              << "Paquets TX émis   : " << tot_tx << " (" << (video_tx_bytes.load() / 1024) << " Ko)\n"
              << "Paquets TX drop   : " << tot_drop << " (saturation file tampon)\n"
              << "Paquets RX reçus  : " << tot_rx << " (" << (video_rx_bytes.load() / 1024) << " Ko)\n"
              << "Paquets RX perdus : " << tot_lost << " (pertes radio sur 38 canaux)\n";

    radio->Stop();
    radio.reset();

    close(udp_sock);
    libusb_release_interface(handle, 0);
    libusb_close(handle);
    libusb_exit(usb_ctx);

    return 0;
}

