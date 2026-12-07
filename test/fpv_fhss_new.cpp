/*
Compilation :
g++ -std=c++20 -O3 -march=native fpv_fhss_new.cpp -I../devourer/src ../devourer/build/libdevourer.a $(pkg-config --cflags --libs libusb-1.0) -lpthread -o fpv_fhss_new

GStreamer (Drone / Master) :
gst-launch-1.0 videotestsrc is-live=true ! \
  video/x-raw,width=960,height=540,framerate=30/1 ! \
  x265enc tune=zerolatency speed-preset=ultrafast bitrate=1200 key-int-max=30 option-string="open-gop=0:scenecut=0:bframes=0:repeat-headers=1:vbv-maxrate=1200:vbv-bufsize=60" ! \
  rtph265pay config-interval=1 mtu=1200 pt=96 ! \
  udpsink host=127.0.0.1 port=5600

GStreamer (Sol / Slave) :
gst-launch-1.0 udpsrc port=5600 caps="application/x-rtp,media=video,clock-rate=90000,encoding-name=H265,payload=96" ! \
  rtpjitterbuffer latency=40 drop-on-latency=false ! \
  rtph265depay ! h265parse ! avdec_h265 output-corrupt=true ! \
  videoconvert ! autovideosink sync=false
*/

#include <algorithm>
#include <arpa/inet.h>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <libusb-1.0/libusb.h>
#include <memory>
#include <numeric>
#include <pthread.h>
#include <random>
#include <sched.h>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

#include "WiFiDriver.h"
#include "IRadio.h"
#include "RxPacket.h"
#include "logger.h"

constexpr std::array<std::pair<uint16_t, uint16_t>, 6> RTL8812AU_DEVICES = {{
    {0x0b05, 0x17d2}, // ASUS USB-AC56
    {0x0bda, 0x8812}, // Realtek générique
    {0x0bda, 0x881a}, // Alfa AWUS036ACH
    {0x2357, 0x0101}, // TP-Link Archer T4U
    {0x2357, 0x010d}, // TP-Link Archer T4U v2
    {0x2604, 0x0012}  // Tenda U12
}};

// Découpage TDD stabilisé pour slots de 50 ms (20 sauts/sec)
constexpr uint64_t SLOT_DURATION_US       = 50000;  // 50 ms par slot
constexpr uint64_t RETUNE_GUARD_US        = 6000;   // 6,0 ms de stabilisation PLL
constexpr uint64_t SAME_CH_GUARD_US       = 1500;   // 1,5 ms si même canal
constexpr uint32_t DOWNLINK_END_US        = 43500;  // Fin fenêtre vidéo à 43,5 ms
constexpr uint32_t EOS_START_US           = 44000;  // Fenêtre EOS : 44,0 -> 45,2 ms
constexpr uint32_t EOS_END_US             = 45200;
constexpr uint32_t UPLINK_START_US        = 45800;  // Fenêtre Uplink : 45,8 -> 48,5 ms
constexpr uint32_t UPLINK_END_US          = 48500;

constexpr uint64_t MASTER_ROLLBACK_SLOTS  = 60;     // 3,0 s sans uplink avant rollback Master
constexpr uint64_t SLAVE_ROLLBACK_SLOTS   = 30;     // 1,5 s sans downlink avant rollback Slave
constexpr uint64_t SLAVE_LOST_LOCK_SLOTS  = 35;     // 1,75 s sans paquet -> repasse en SEARCH
constexpr uint64_t AFH_BAN_DURATION_SLOTS = 200;    // 10 secondes de quarantaine

constexpr uint16_t UDP_VIDEO_PORT         = 5600;
constexpr size_t   MAX_UDP_PAYLOAD        = 1400;
constexpr float    MIN_SAFE_SNR_DB        = 11.0f;
constexpr float    MAX_SAFE_LOSS_PCT      = 25.0f;  // Bannissement si perte > 25 % sur 8 passages

const std::vector<uint8_t> CHANNELS_2G = {
    1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13
};

const std::vector<uint8_t> CHANNELS_5G = {
    36, 40, 44, 48, 52, 56, 60, 64,
    100, 104, 108, 112, 116, 120, 124, 128, 132, 136, 140,
    149, 153, 157, 161, 165
};

std::atomic<bool> g_running{true};

void handle_signal(int) {
    g_running.store(false);
}

#pragma pack(push, 1)
struct FpvRadiotapTx {
    uint8_t  it_version  = 0;
    uint8_t  it_pad      = 0;
    uint16_t it_len      = 13;
    uint32_t it_present  = (1 << 15) | (1 << 19);
    uint16_t tx_flags    = 0x0008; // NOACK
    uint8_t  mcs_known   = 0x17;   // BW | MCS | GI | STBC
    uint8_t  mcs_flags   = 0x24;   // 20MHz | SGI | STBC 1-stream
    uint8_t  mcs_index   = 3;      // MCS 3 SGI + STBC (Vidéo), MCS 1 SGI + STBC (Uplink)
};

struct FpvDownlinkFrame {
    uint16_t frame_control   = 0x0008;
    uint16_t duration        = 0;
    uint8_t  addr1[6]        = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    uint8_t  addr2[6]        = {0x57, 0x42, 0x00, 0x00, 0x00, 0x01};
    uint8_t  addr3[6]        = {0x57, 0x42, 0x00, 0x00, 0x00, 0x01};
    uint16_t seq_ctrl        = 0;
    uint16_t magic           = 0xF912;
    uint8_t  band_id         = 1;
    uint32_t slot_index      = 0;
    uint16_t slot_offset_us  = 0;
    uint32_t active_mask     = 0xFFFFFFFF;
    uint32_t echo_mask       = 0xFFFFFFFF;
    uint8_t  echo_band       = 1;
    uint32_t echo_apply_slot = 0;
    uint32_t pkt_seq         = 0;
    uint8_t  end_of_slot     = 0;
    uint16_t payload_len     = 0;
};

struct FpvUplinkFrame {
    uint16_t frame_control = 0x0008;
    uint16_t duration      = 0;
    uint8_t  addr1[6]      = {0x57, 0x42, 0x00, 0x00, 0x00, 0x01};
    uint8_t  addr2[6]      = {0x57, 0x42, 0x00, 0x00, 0x00, 0x02};
    uint8_t  addr3[6]      = {0x57, 0x42, 0x00, 0x00, 0x00, 0x01};
    uint16_t seq_ctrl      = 0;
    uint16_t magic         = 0x5550;
    uint8_t  target_band   = 1;
    uint32_t slot_index    = 0;
    uint32_t channel_mask  = 0xFFFFFFFF;
    uint32_t apply_at_slot = 0;
    uint16_t rc_channels[8]= {1500, 1500, 1000, 1500, 1000, 1000, 1000, 1000};
};
#pragma pack(pop)

struct AtomicChannelStats {
    std::atomic<int32_t>  snr_a_x100{1500};
    std::atomic<int32_t>  snr_b_x100{1500};
    std::atomic<uint32_t> rx_ok{0};
    std::atomic<uint32_t> rx_video_ok{0};
    std::atomic<uint32_t> rx_video_lost{0};
    uint32_t slots_used     = 0;
    uint32_t empty_slots    = 0;
    uint64_t ban_until_slot = 0;
};
inline uint64_t now_us() {
    using namespace std::chrono;
    return duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
}

inline void precise_sleep_until(uint64_t target_us) {
    uint64_t now = now_us();
    if (target_us <= now) return;
    uint64_t diff = target_us - now;
    if (diff > 400) {
        std::this_thread::sleep_for(std::chrono::microseconds(diff - 300));
    }
    while (now_us() < target_us && g_running.load()) {
        std::this_thread::yield();
    }
}

void enable_realtime_priority() {
    sched_param param{};
    param.sched_priority = 40;
    pthread_setschedparam(pthread_self(), SCHED_FIFO, &param);
}

bool is_h265_key_rtp_packet(const uint8_t* rtp, size_t len) {
    if (len < 15) return false;
    uint8_t cc = rtp[0] & 0x0F;
    size_t hdr_len = 12 + cc * 4;
    if (rtp[0] & 0x10) {
        if (len < hdr_len + 4) return false;
        uint16_t ext_words = (static_cast<uint16_t>(rtp[hdr_len + 2]) << 8) | rtp[hdr_len + 3];
        hdr_len += 4 + ext_words * 4;
    }
    if (len <= hdr_len + 2) return false;

    const uint8_t* payload = rtp + hdr_len;
    uint8_t nal_type = (payload[0] >> 1) & 0x3F;
    if (nal_type == 49) {
        nal_type = payload[2] & 0x3F;
    }
    return (nal_type >= 19 && nal_type <= 21) || (nal_type >= 32 && nal_type <= 34);
}

inline const std::vector<uint8_t>& get_band_channels(uint8_t band_id) {
    return (band_id == 0) ? CHANNELS_2G : CHANNELS_5G;
}

std::vector<uint8_t> build_base_hop_table(const std::vector<uint8_t>& channels, uint32_t seed, size_t len = 256) {
    std::vector<uint8_t> seq;
    seq.reserve(len);
    std::mt19937 rng(seed);
    while (seq.size() < len) {
        std::vector<uint8_t> block = channels;
        std::shuffle(block.begin(), block.end(), rng);
        if (!seq.empty() && block.size() > 1 && seq.back() == block.front()) {
            std::swap(block.front(), block.back());
        }
        seq.insert(seq.end(), block.begin(), block.end());
    }
    seq.resize(len);
    return seq;
}

std::vector<uint8_t> apply_channel_mask(const std::vector<uint8_t>& base_table,
                                          const std::vector<uint8_t>& channels,
                                          uint32_t mask) {
    std::vector<uint8_t> valid;
    for (size_t i = 0; i < channels.size() && i < 32; ++i) {
        if (mask & (1u << i)) valid.push_back(channels[i]);
    }
    if (valid.empty()) return base_table;

    std::vector<uint8_t> out = base_table;
    for (size_t i = 0; i < out.size(); ++i) {
        if (std::find(valid.begin(), valid.end(), out[i]) == valid.end()) {
            out[i] = valid[i % valid.size()];
        }
    }
    return out;
}

void warmup_all_bands(IRadio* radio, uint8_t restore_ch) {
    for (uint8_t ch : CHANNELS_2G) {
        radio->FastRetune(ch, true);
    }
    for (uint8_t ch : CHANNELS_5G) {
        radio->FastRetune(ch, true);
    }
    radio->FastRetune(restore_ch, true);
}
void run_master(IRadio* radio, uint32_t seed) {
    enable_realtime_priority();

    const auto table_2g = build_base_hop_table(CHANNELS_2G, seed);
    const auto table_5g = build_base_hop_table(CHANNELS_5G, seed);

    uint8_t active_band = 1;
    auto active_hop_table = table_5g;

    int udp_fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (udp_fd < 0) return;

    int rcv_buf_sz = 32 * 1024;
    int snd_buf_sz = 128 * 1024;
    setsockopt(udp_fd, SOL_SOCKET, SO_RCVBUF, &rcv_buf_sz, sizeof(rcv_buf_sz));
    setsockopt(udp_fd, SOL_SOCKET, SO_SNDBUF, &snd_buf_sz, sizeof(snd_buf_sz));
    fcntl(udp_fd, F_SETFL, fcntl(udp_fd, F_GETFL, 0) | O_NONBLOCK);

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(UDP_VIDEO_PORT);
    if (bind(udp_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        close(udp_fd);
        return;
    }

    std::atomic<uint64_t> current_slot_atomic{0};
    std::atomic<uint64_t> last_uplink_slot{0};
    std::atomic<uint32_t> echo_mask{0xFFFFFFFF};
    std::atomic<uint8_t>  echo_band{1};
    std::atomic<uint32_t> echo_apply_slot{0};
    std::atomic<uint32_t> uplink_rx_sec{0};

    std::thread rx_thread([&]() {
        radio->StartRxLoop([&](const Packet& pkt) {
            if (pkt.RxAtrib.pkt_rpt_type != RX_PACKET_TYPE::NORMAL_RX || pkt.RxAtrib.crc_err) return;

            const size_t fcs_len = pkt.RxAtrib.fcs_present ? 4 : 0;
            if (pkt.Data.size() < sizeof(FpvUplinkFrame) + fcs_len) return;

            const auto* up = reinterpret_cast<const FpvUplinkFrame*>(pkt.Data.data());
            if (up->magic != 0x5550) return;

            uint64_t slot = current_slot_atomic.load();
            last_uplink_slot.store(slot);
            uplink_rx_sec.fetch_add(1);

            if (up->apply_at_slot > slot) {
                echo_mask.store(up->channel_mask);
                echo_band.store(up->target_band);
                echo_apply_slot.store(up->apply_at_slot);
            }
        });
    });

    std::vector<uint8_t> tx_buf(sizeof(FpvRadiotapTx) + sizeof(FpvDownlinkFrame) + MAX_UDP_PAYLOAD);
    auto* rtap = reinterpret_cast<FpvRadiotapTx*>(tx_buf.data());
    auto* hdr  = reinterpret_cast<FpvDownlinkFrame*>(tx_buf.data() + sizeof(FpvRadiotapTx));
    uint8_t* payload_ptr = tx_buf.data() + sizeof(FpvRadiotapTx) + sizeof(FpvDownlinkFrame);
    *rtap = FpvRadiotapTx{};
    rtap->mcs_index = 3;

    const uint64_t t0 = now_us();
    uint64_t slot_ready_us = t0;
    uint64_t last_slot = UINT64_MAX;
    uint8_t current_ch = active_hop_table[0];
    uint32_t active_mask = 0xFFFFFFFF;
    uint16_t seq_num = 0;
    uint32_t video_pkt_seq = 0;
    uint32_t last_beacon_bucket = 99;
    bool eos_sent_this_slot = false;
    int burst_dup_count = 1;

    uint64_t last_hb_us = t0;
    uint64_t tx_bytes_sec = 0;
    uint32_t tx_pkts_sec = 0;

    std::cout << "[MASTER] Démarré (Slot 50ms / 20Hz | CCA ON + AFH Loss-Aware + Double EOS | MCS 3 SGI + STBC)\n";
    while (g_running.load()) {
        uint64_t now = now_us();
        uint64_t elapsed = now - t0;
        uint64_t slot = elapsed / SLOT_DURATION_US;
        uint32_t offset_us = static_cast<uint32_t>(elapsed % SLOT_DURATION_US);
        current_slot_atomic.store(slot);

        if (slot != last_slot) {
            bool table_dirty = false;
            uint32_t apply_slot = echo_apply_slot.load();

            if (apply_slot != 0 && slot >= apply_slot) {
                uint8_t  target_b = echo_band.load();
                uint32_t target_m = echo_mask.load();
                if (target_b != active_band || target_m != active_mask) {
                    active_band = target_b;
                    active_mask = target_m;
                    table_dirty = true;
                }
                echo_apply_slot.store(0);
            }

            if ((active_band != 1 || active_mask != 0xFFFFFFFF) &&
                (slot - last_uplink_slot.load() > MASTER_ROLLBACK_SLOTS)) {
                active_band = 1;
                active_mask = 0xFFFFFFFF;
                echo_band.store(1);
                echo_mask.store(0xFFFFFFFF);
                echo_apply_slot.store(0);
                table_dirty = true;
            }

            if (table_dirty) {
                const auto& base_tbl = (active_band == 0) ? table_2g : table_5g;
                active_hop_table = apply_channel_mask(base_tbl, get_band_channels(active_band), active_mask);
            }

            uint8_t target_ch = active_hop_table[slot % active_hop_table.size()];
            if (target_ch != current_ch) {
                radio->FastRetune(target_ch, true);
                current_ch = target_ch;
                slot_ready_us = now_us() + RETUNE_GUARD_US;
            } else {
                slot_ready_us = now_us() + SAME_CH_GUARD_US;
            }
            last_slot = slot;
            last_beacon_bucket = 99;
            eos_sent_this_slot = false;
            burst_dup_count = 1;
            now = now_us();
            offset_us = static_cast<uint32_t>((now - t0) % SLOT_DURATION_US);
        }

        if (now >= slot_ready_us && offset_us < DOWNLINK_END_US) {
            ssize_t n = recv(udp_fd, payload_ptr, MAX_UDP_PAYLOAD, 0);
            if (n > 0) {
                uint32_t cur_seq = video_pkt_seq++;
                *hdr = FpvDownlinkFrame{};
                hdr->seq_ctrl        = (seq_num++ << 4);
                hdr->band_id         = active_band;
                hdr->slot_index      = static_cast<uint32_t>(slot);
                hdr->slot_offset_us  = static_cast<uint16_t>(offset_us);
                hdr->active_mask     = active_mask;
                hdr->echo_mask       = echo_mask.load();
                hdr->echo_band       = echo_band.load();
                hdr->echo_apply_slot = echo_apply_slot.load();
                hdr->pkt_seq         = cur_seq;
                hdr->end_of_slot     = 0;
                hdr->payload_len     = static_cast<uint16_t>(n);

                size_t total_len = sizeof(FpvRadiotapTx) + sizeof(FpvDownlinkFrame) + static_cast<size_t>(n);
                radio->send_packet(tx_buf.data(), total_len);

                bool is_critical = (burst_dup_count > 0) || (n < 300) ||
                                   is_h265_key_rtp_packet(payload_ptr, static_cast<size_t>(n));
                if (is_critical && (offset_us + 800 < DOWNLINK_END_US)) {
                    precise_sleep_until(now_us() + 300);
                    hdr->seq_ctrl = (seq_num++ << 4);
                    radio->send_packet(tx_buf.data(), total_len);
                    if (burst_dup_count > 0) burst_dup_count--;
                }

                tx_bytes_sec += static_cast<uint64_t>(n);
                tx_pkts_sec++;

                uint64_t pacing_us = std::max<uint64_t>(80, static_cast<uint64_t>(n) / 3);
                precise_sleep_until(now_us() + pacing_us);
            } else {
                uint32_t bucket = offset_us / 10000;
                if (bucket != last_beacon_bucket && offset_us < 41500) {
                    *hdr = FpvDownlinkFrame{};
                    hdr->seq_ctrl        = (seq_num++ << 4);
                    hdr->band_id         = active_band;
                    hdr->slot_index      = static_cast<uint32_t>(slot);
                    hdr->slot_offset_us  = static_cast<uint16_t>(offset_us);
                    hdr->active_mask     = active_mask;
                    hdr->echo_mask       = echo_mask.load();
                    hdr->echo_band       = echo_band.load();
                    hdr->echo_apply_slot = echo_apply_slot.load();
                    hdr->end_of_slot     = 0;
                    hdr->payload_len     = 0;
                    radio->send_packet(tx_buf.data(), sizeof(FpvRadiotapTx) + sizeof(FpvDownlinkFrame));
                    last_beacon_bucket = bucket;
                }
                std::this_thread::sleep_for(std::chrono::microseconds(50));
            }
        } else if (offset_us >= EOS_START_US && offset_us < EOS_END_US && !eos_sent_this_slot) {
            for (int rep = 0; rep < 2; ++rep) {
                uint32_t cur_off = static_cast<uint32_t>((now_us() - t0) % SLOT_DURATION_US);
                *hdr = FpvDownlinkFrame{};
                hdr->seq_ctrl        = (seq_num++ << 4);
                hdr->band_id         = active_band;
                hdr->slot_index      = static_cast<uint32_t>(slot);
                hdr->slot_offset_us  = static_cast<uint16_t>(cur_off);
                hdr->active_mask     = active_mask;
                hdr->echo_mask       = echo_mask.load();
                hdr->echo_band       = echo_band.load();
                hdr->echo_apply_slot = echo_apply_slot.load();
                hdr->end_of_slot     = 1;
                hdr->payload_len     = 0;
                radio->send_packet(tx_buf.data(), sizeof(FpvRadiotapTx) + sizeof(FpvDownlinkFrame));
                if (rep == 0) {
                    precise_sleep_until(now_us() + 450);
                }
            }
            eos_sent_this_slot = true;
        } else {
            std::this_thread::sleep_for(std::chrono::microseconds(100));
        }

        if (now - last_hb_us >= 1000000) {
            uint32_t kbps = static_cast<uint32_t>((tx_bytes_sec * 8) / 1000);
            uint32_t up_cnt = uplink_rx_sec.exchange(0);
            std::cout << "[HB MASTER] " << (active_band == 1 ? "5GHz" : "2.4GHz")
                      << " | CH:" << static_cast<int>(current_ch)
                      << " | Mask:0x" << std::hex << active_mask << std::dec
                      << " | TX:" << kbps << " kbps (" << tx_pkts_sec << " pkt/s)"
                      << " | UL:" << up_cnt << " pkt/s\n";
            tx_bytes_sec = 0;
            tx_pkts_sec = 0;
            last_hb_us = now;
        }
    }

    radio->StopRxLoop();
    rx_thread.join();
    close(udp_fd);
}
void run_slave(IRadio* radio, uint32_t seed) {
    enable_realtime_priority();

    const auto table_2g = build_base_hop_table(CHANNELS_2G, seed);
    const auto table_5g = build_base_hop_table(CHANNELS_5G, seed);

    uint8_t active_band = 1;
    auto active_hop_table = table_5g;

    std::vector<uint8_t> scan_list = CHANNELS_5G;
    scan_list.insert(scan_list.end(), CHANNELS_2G.begin(), CHANNELS_2G.end());

    int udp_fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (udp_fd < 0) return;
    int buf_sz = 256 * 1024;
    setsockopt(udp_fd, SOL_SOCKET, SO_RCVBUF, &buf_sz, sizeof(buf_sz));
    setsockopt(udp_fd, SOL_SOCKET, SO_SNDBUF, &buf_sz, sizeof(buf_sz));

    sockaddr_in gs_addr{};
    gs_addr.sin_family = AF_INET;
    gs_addr.sin_port = htons(UDP_VIDEO_PORT);
    inet_pton(AF_INET, "127.0.0.1", &gs_addr.sin_addr);

    std::array<AtomicChannelStats, 256> afh_stats{};

    std::atomic<bool> locked{false};
    std::atomic<int64_t> master_t0_est{0};
    std::atomic<uint64_t> last_rx_slot{0};
    std::atomic<uint64_t> eos_next_slot{0};
    std::atomic<uint8_t> current_ch{scan_list[0]};
    std::atomic<uint8_t> master_active_band{1};
    std::atomic<uint32_t> master_active_mask{0xFFFFFFFF};
    std::atomic<uint32_t> rx_echo_mask{0xFFFFFFFF};
    std::atomic<uint8_t> rx_echo_band{1};
    std::atomic<uint32_t> rx_echo_apply_slot{0};
    std::atomic<uint64_t> rx_bytes_sec{0};
    std::atomic<uint32_t> rx_pkts_sec{0};
    std::atomic<uint32_t> rx_lost_sec{0};

    uint32_t last_video_seq = 0;
    bool has_video_seq = false;

    std::thread rx_thread([&]() {
        radio->StartRxLoop([&](const Packet& pkt) {
            if (pkt.RxAtrib.pkt_rpt_type != RX_PACKET_TYPE::NORMAL_RX || pkt.RxAtrib.crc_err) return;

            const size_t fcs_len = pkt.RxAtrib.fcs_present ? 4 : 0;
            if (pkt.Data.size() < sizeof(FpvDownlinkFrame) + fcs_len) return;

            const auto* hdr = reinterpret_cast<const FpvDownlinkFrame*>(pkt.Data.data());
            if (hdr->magic != 0xF912) return;
            if (pkt.Data.size() < sizeof(FpvDownlinkFrame) + hdr->payload_len + fcs_len) return;

            uint64_t rx_now = now_us();
            uint64_t master_elapsed = (static_cast<uint64_t>(hdr->slot_index) * SLOT_DURATION_US) + hdr->slot_offset_us;
            int64_t est_t0 = static_cast<int64_t>(rx_now) - static_cast<int64_t>(master_elapsed);

            if (!locked.load()) {
                master_t0_est.store(est_t0);
                last_rx_slot.store(hdr->slot_index);
                locked.store(true);
                std::cout << "[SLAVE] Verrouillé sur " << (hdr->band_id == 1 ? "5GHz" : "2.4GHz")
                          << " (slot " << hdr->slot_index << ")\n";
            } else {
                int64_t prev = master_t0_est.load();
                int64_t diff = est_t0 - prev;
                if (diff < 0 && diff > -8000) {
                    master_t0_est.store(prev + (diff / 4));
                } else if (diff >= 0 && diff < 8000) {
                    master_t0_est.store(prev + (diff / 32));
                }
                last_rx_slot.store(hdr->slot_index);
            }

            if (hdr->end_of_slot == 1) {
                eos_next_slot.store(static_cast<uint64_t>(hdr->slot_index) + 1);
            }

            master_active_band.store(hdr->band_id);
            master_active_mask.store(hdr->active_mask);
            rx_echo_mask.store(hdr->echo_mask);
            rx_echo_band.store(hdr->echo_band);
            rx_echo_apply_slot.store(hdr->echo_apply_slot);

            uint8_t ch = current_ch.load();
            auto& st = afh_stats[ch];
            if (pkt.RxAtrib.physt) {
                int snr_a = std::max<int>(0, pkt.RxAtrib.snr[0]);
                int snr_b = std::max<int>(0, pkt.RxAtrib.snr[1]);
                int32_t old_a = st.snr_a_x100.load();
                int32_t old_b = st.snr_b_x100.load();
                st.snr_a_x100.store((old_a * 80 + snr_a * 2000) / 100);
                st.snr_b_x100.store((old_b * 80 + snr_b * 2000) / 100);
            }
            st.rx_ok.fetch_add(1);

            if (hdr->payload_len > 0) {
                if (has_video_seq) {
                    if (last_video_seq > hdr->pkt_seq && (last_video_seq - hdr->pkt_seq) > 100) {
                        has_video_seq = false;
                    } else if (hdr->pkt_seq <= last_video_seq) {
                        return;
                    } else if (hdr->pkt_seq > last_video_seq + 1) {
                        uint32_t lost_now = hdr->pkt_seq - last_video_seq - 1;
                        rx_lost_sec.fetch_add(lost_now);
                        st.rx_video_lost.fetch_add(lost_now);
                    }
                }
                last_video_seq = hdr->pkt_seq;
                has_video_seq = true;

                const uint8_t* video_ptr = pkt.Data.data() + sizeof(FpvDownlinkFrame);
                sendto(udp_fd, video_ptr, hdr->payload_len, 0,
                       reinterpret_cast<sockaddr*>(&gs_addr), sizeof(gs_addr));
                rx_bytes_sec.fetch_add(hdr->payload_len);
                rx_pkts_sec.fetch_add(1);
                st.rx_video_ok.fetch_add(1);
            }
        });
    });
    std::vector<uint8_t> uplink_buf(sizeof(FpvRadiotapTx) + sizeof(FpvUplinkFrame));
    auto* up_rtap = reinterpret_cast<FpvRadiotapTx*>(uplink_buf.data());
    auto* up_hdr  = reinterpret_cast<FpvUplinkFrame*>(uplink_buf.data() + sizeof(FpvRadiotapTx));
    *up_rtap = FpvRadiotapTx{};
    up_rtap->mcs_index = 1;

    uint64_t tuned_slot = UINT64_MAX;
    uint32_t active_mask = 0xFFFFFFFF;
    uint32_t pending_mask = 0xFFFFFFFF;
    uint8_t  pending_band = 1;
    uint32_t pending_apply_slot = 0;
    uint16_t up_seq_num = 0;
    bool uplink_sent_this_slot = false;
    size_t scan_idx = 0;
    uint64_t last_scan_us = now_us();
    uint64_t last_hb_us = last_scan_us;

    std::cout << "[SLAVE] Recherche sur les 37 canaux (Slots 50ms / 20Hz)...\n";

    while (g_running.load()) {
        uint64_t now = now_us();

        if (locked.load()) {
            int64_t synced_elapsed = static_cast<int64_t>(now) - master_t0_est.load();
            if (synced_elapsed < 0) synced_elapsed = 0;
            uint64_t clock_slot = static_cast<uint64_t>(synced_elapsed) / SLOT_DURATION_US;
            uint32_t offset_us  = static_cast<uint32_t>(synced_elapsed % SLOT_DURATION_US);

            uint64_t target_slot = clock_slot;
            if (tuned_slot != UINT64_MAX) {
                uint64_t eos = eos_next_slot.load();
                if (eos > tuned_slot) {
                    target_slot = eos;
                } else if (clock_slot > tuned_slot) {
                    target_slot = clock_slot;
                } else if (offset_us >= 49000) {
                    target_slot = clock_slot + 1;
                } else {
                    target_slot = tuned_slot;
                }
            }

            if (target_slot != tuned_slot) {
                if (tuned_slot != UINT64_MAX) {
                    uint8_t prev_ch = current_ch.load();
                    auto& st = afh_stats[prev_ch];
                    uint32_t ok_cnt = st.rx_ok.exchange(0);
                    st.slots_used++;

                    if (ok_cnt == 0) {
                        st.empty_slots++;
                    } else {
                        st.empty_slots = 0;
                    }

                    bool dead_channel = (st.empty_slots >= 3);
                    bool weak_channel = false;
                    bool congested_channel = false;

                    if (st.slots_used >= 8) {
                        float sa = st.snr_a_x100.load() / 100.0f;
                        float sb = st.snr_b_x100.load() / 100.0f;
                        float eff_snr = 10.0f * std::log10(std::pow(10.0f, sa / 10.0f) + std::pow(10.0f, sb / 10.0f));
                        if (eff_snr < MIN_SAFE_SNR_DB) {
                            weak_channel = true;
                        }

                        uint32_t v_ok   = st.rx_video_ok.exchange(0);
                        uint32_t v_lost = st.rx_video_lost.exchange(0);
                        uint32_t v_tot  = v_ok + v_lost;
                        if (v_tot >= 25) {
                            float ch_loss_pct = (100.0f * v_lost) / static_cast<float>(v_tot);
                            if (ch_loss_pct > MAX_SAFE_LOSS_PCT) {
                                congested_channel = true;
                            }
                        }

                        st.slots_used = 0;
                    }

                    if (dead_channel || weak_channel || congested_channel) {
                        st.ban_until_slot = target_slot + AFH_BAN_DURATION_SLOTS;
                        st.empty_slots = 0;
                        st.slots_used = 0;
                        st.rx_video_ok.store(0);
                        st.rx_video_lost.store(0);
                        st.snr_a_x100.store(static_cast<int32_t>((MIN_SAFE_SNR_DB + 2.0f) * 100));
                        st.snr_b_x100.store(static_cast<int32_t>((MIN_SAFE_SNR_DB + 2.0f) * 100));
                    }
                }

                bool table_dirty = false;
                bool confirmed = (pending_apply_slot != 0 &&
                                  rx_echo_mask.load() == pending_mask &&
                                  rx_echo_band.load() == pending_band &&
                                  rx_echo_apply_slot.load() == pending_apply_slot);

                if (pending_apply_slot != 0) {
                    if (target_slot == pending_apply_slot - 1 && !confirmed) {
                        pending_apply_slot = 0;
                        pending_mask = active_mask;
                        pending_band = active_band;
                    } else if (target_slot >= pending_apply_slot && confirmed) {
                        active_mask = pending_mask;
                        active_band = pending_band;
                        pending_apply_slot = 0;
                        table_dirty = true;
                    }
                }

                uint8_t  m_band = master_active_band.load();
                uint32_t m_mask = master_active_mask.load();
                if (pending_apply_slot == 0 && (m_band != active_band || m_mask != active_mask)) {
                    active_band = m_band;
                    active_mask = m_mask;
                    table_dirty = true;
                }

                if ((active_band != 1 || active_mask != 0xFFFFFFFF) &&
                    (target_slot - last_rx_slot.load() > SLAVE_ROLLBACK_SLOTS)) {
                    active_band = 1;
                    active_mask = 0xFFFFFFFF;
                    pending_apply_slot = 0;
                    table_dirty = true;
                }

                if (table_dirty) {
                    const auto& base_tbl = (active_band == 0) ? table_2g : table_5g;
                    active_hop_table = apply_channel_mask(base_tbl, get_band_channels(active_band), active_mask);
                }

                if (target_slot > last_rx_slot.load() + SLAVE_LOST_LOCK_SLOTS) {
                    locked.store(false);
                    active_band = 1;
                    active_mask = 0xFFFFFFFF;
                    active_hop_table = table_5g;
                    scan_idx = 0;
                    tuned_slot = UINT64_MAX;
                    eos_next_slot.store(0);
                    has_video_seq = false;
                    radio->FastRetune(scan_list[0], true);
                    current_ch.store(scan_list[0]);
                    last_scan_us = now;
                    continue;
                }

                uint8_t target_ch = active_hop_table[target_slot % active_hop_table.size()];
                if (target_ch != current_ch.load()) {
                    radio->FastRetune(target_ch, true);
                    current_ch.store(target_ch);
                }

                tuned_slot = target_slot;
                uplink_sent_this_slot = false;
            }

            if (offset_us >= UPLINK_START_US && offset_us <= UPLINK_END_US && !uplink_sent_this_slot) {
                const auto& band_chs = get_band_channels(active_band);
                uint32_t new_mask = 0;
                size_t active_cnt = 0;
                for (size_t i = 0; i < band_chs.size() && i < 32; ++i) {
                    if (clock_slot >= afh_stats[band_chs[i]].ban_until_slot) {
                        new_mask |= (1u << i);
                        active_cnt++;
                    }
                }

                uint8_t next_band = active_band;
                if (active_cnt < 3) {
                    next_band = (active_band == 1) ? 0 : 1;
                    new_mask = 0xFFFFFFFF;
                }

                if ((new_mask != active_mask || next_band != active_band) && pending_apply_slot == 0) {
                    pending_mask = new_mask;
                    pending_band = next_band;
                    uint32_t lead = (next_band != active_band) ? 6 : 4;
                    pending_apply_slot = static_cast<uint32_t>(clock_slot + lead);
                }

                *up_hdr = FpvUplinkFrame{};
                up_hdr->seq_ctrl      = (up_seq_num++ << 4);
                up_hdr->target_band   = (pending_apply_slot != 0) ? pending_band : active_band;
                up_hdr->slot_index    = static_cast<uint32_t>(clock_slot);
                up_hdr->channel_mask  = (pending_apply_slot != 0) ? pending_mask : active_mask;
                up_hdr->apply_at_slot = pending_apply_slot;

                radio->send_packet(uplink_buf.data(), uplink_buf.size());

                precise_sleep_until(now_us() + 500);
                up_hdr->seq_ctrl = (up_seq_num++ << 4);
                radio->send_packet(uplink_buf.data(), uplink_buf.size());

                uplink_sent_this_slot = true;
            }
        } else {
            uint64_t dwell_us = (scan_idx == 0) ? (SLOT_DURATION_US * 2) : SLOT_DURATION_US;
            if (now - last_scan_us > dwell_us) {
                scan_idx = (scan_idx + 1) % scan_list.size();
                uint8_t next_scan = scan_list[scan_idx];
                radio->FastRetune(next_scan, true);
                current_ch.store(next_scan);
                last_scan_us = now;
            }
        }
        if (now - last_hb_us >= 1000000) {
            uint64_t bytes = rx_bytes_sec.exchange(0);
            uint32_t pkts  = rx_pkts_sec.exchange(0);
            uint32_t lost  = rx_lost_sec.exchange(0);
            uint32_t total = pkts + lost;
            float loss_pct = (total > 0) ? (100.0f * lost / total) : 0.0f;

            uint32_t kbps  = static_cast<uint32_t>((bytes * 8) / 1000);
            uint8_t ch     = current_ch.load();
            float snr_a    = afh_stats[ch].snr_a_x100.load() / 100.0f;
            float snr_b    = afh_stats[ch].snr_b_x100.load() / 100.0f;

            std::cout << "[HB SLAVE] " << (locked.load() ? "LOCKED" : "SEARCH")
                      << " | " << (active_band == 1 ? "5GHz" : "2.4GHz")
                      << " | CH:" << static_cast<int>(ch)
                      << " | Mask:0x" << std::hex << active_mask << std::dec
                      << " | SNR:" << static_cast<int>(snr_a) << "/" << static_cast<int>(snr_b) << " dB"
                      << " | RX:" << kbps << " kbps (" << pkts << " ok / " << lost << " lost = "
                      << static_cast<int>(loss_pct * 10) / 10.0f << "%)\n";
            last_hb_us = now;
        }

        std::this_thread::sleep_for(std::chrono::microseconds(150));
    }

    radio->StopRxLoop();
    rx_thread.join();
    close(udp_fd);
}

libusb_device_handle* open_rtl8812au(libusb_context* ctx) {
    for (const auto& [vid, pid] : RTL8812AU_DEVICES) {
        libusb_device_handle* handle = libusb_open_device_with_vid_pid(ctx, vid, pid);
        if (handle) {
            std::cout << "[USB] Dongle détecté (" << std::hex << vid << ":" << pid << std::dec << ")\n";
            return handle;
        }
    }
    return nullptr;
}

int main(int argc, char* argv[]) {
    std::signal(SIGINT, handle_signal);
    std::signal(SIGTERM, handle_signal);

    if (argc < 2 || (std::string(argv[1]) != "master" && std::string(argv[1]) != "slave")) {
        std::cerr << "Usage: " << argv[0] << " <master|slave>\n";
        return 1;
    }

    const bool is_master = (std::string(argv[1]) == "master");
    const uint32_t seed = 0x12345678;

    libusb_context* ctx = nullptr;
    libusb_init(&ctx);
    libusb_device_handle* handle = open_rtl8812au(ctx);
    if (!handle) {
        std::cerr << "[ERREUR] Aucun dongle RTL8812AU compatible trouvé.\n";
        libusb_exit(ctx);
        return 1;
    }
    if (libusb_kernel_driver_active(handle, 0) == 1) {
        libusb_detach_kernel_driver(handle, 0);
    }
    if (libusb_claim_interface(handle, 0) < 0) {
        std::cerr << "[ERREUR] Interface USB 0 occupée.\n";
        libusb_close(handle);
        libusb_exit(ctx);
        return 1;
    }

    auto logger = std::make_shared<Logger>();
    logger->set_level(Logger::Level::Warn);
    logger->events().configure(nullptr);

    WiFiDriver driver(logger);
    auto radio = driver.CreateRadio(handle, ctx);
    if (!radio) {
        std::cerr << "[ERREUR] CreateRadio a échoué.\n";
        libusb_release_interface(handle, 0);
        libusb_close(handle);
        libusb_exit(ctx);
        return 1;
    }

    const auto initial_5g_table = build_base_hop_table(CHANNELS_5G, seed);
    uint8_t start_ch = is_master ? initial_5g_table[0] : CHANNELS_5G[0];

    SelectedChannel cfg{start_ch, 0, CHANNEL_WIDTH_20};
    radio->InitWrite(cfg);
    radio->SetCcaMode(true); // CCA actif pour éviter les collisions avec le Wi-Fi voisin

    warmup_all_bands(radio.get(), start_ch);

    if (is_master) {
        run_master(radio.get(), seed);
    } else {
        run_slave(radio.get(), seed);
    }

    std::cout << "\n[SYSTEM] Arrêt propre du matériel radio et libération USB...\n";
    radio->Stop();
    radio.reset();
    libusb_release_interface(handle, 0);
    libusb_close(handle);
    libusb_exit(ctx);
    return 0;
}

