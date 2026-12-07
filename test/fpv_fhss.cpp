/*
g++ -std=c++20 -O2 fpv_fhss.cpp -I../devourer/src ../devourer/build/libdevourer.a $(pkg-config --cflags --libs libusb-1.0) -lpthread -o fpv_fhss


./fpv_fhss slave 

gst-launch-1.0 udpsrc port=5600 caps="application/x-rtp,media=video,clock-rate=90000,encoding-name=H265,payload=96" ! \
  rtpjitterbuffer latency=30 drop-on-latency=true ! \
  rtph265depay ! h265parse ! avdec_h265 ! \
  videoconvert ! autovideosink sync=false


./fpv_fhss master 

gst-launch-1.0 videotestsrc is-live=true ! \
  video/x-raw,width=1280,height=720,framerate=60/1 ! \
  x265enc tune=zerolatency speed-preset=ultrafast bitrate=2200 key-int-max=10 option-string="bframes=0:repeat-headers=1:vbv-maxrate=2200:vbv-bufsize=300" ! \
  rtph265pay config-interval=1 mtu=1300 pt=96 ! \
  udpsink host=127.0.0.1 port=5600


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
#include <random>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include "WiFiDriver.h"
#include "IRadio.h"
#include "RxPacket.h"
#include "DeviceConfig.h"
#include "logger.h"

constexpr uint16_t TARGET_VID            = 0x0b05;
constexpr uint16_t TARGET_PID            = 0x17d2;
constexpr uint64_t SLOT_DURATION_US      = 50000; // 50 ms par slot (20 sauts/sec)
constexpr uint64_t MASTER_ROLLBACK_SLOTS = 20;
constexpr uint64_t SLAVE_ROLLBACK_SLOTS  = 10;
constexpr uint16_t UDP_VIDEO_PORT        = 5600;
constexpr size_t   MAX_UDP_PAYLOAD       = 1400;
constexpr float    MIN_SAFE_SNR_DB       = 11.0f;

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
    uint8_t  mcs_flags   = 0x24;   // 20MHz | SGI | STBC 1-stream (2 antennes)
    uint8_t  mcs_index   = 3;      // MCS 3 SGI (Vidéo), MCS 1 SGI (Uplink)
};

struct FpvDownlinkFrame {
    uint16_t frame_control   = 0x0008;
    uint16_t duration        = 0;
    uint8_t  addr1[6]        = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    uint8_t  addr2[6]        = {0x57, 0x42, 0x00, 0x00, 0x00, 0x01};
    uint8_t  addr3[6]        = {0x57, 0x42, 0x00, 0x00, 0x00, 0x01};
    uint16_t seq_ctrl        = 0;
    uint16_t magic           = 0xF912;
    uint8_t  band_id         = 1;      // 0 = 2.4 GHz, 1 = 5 GHz
    uint32_t slot_index      = 0;
    uint16_t slot_offset_us  = 0;
    uint32_t active_mask     = 0xFFFFFFFF;
    uint32_t echo_mask       = 0xFFFFFFFF;
    uint8_t  echo_band       = 1;
    uint32_t echo_apply_slot = 0;
    uint32_t pkt_seq         = 0;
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
    uint8_t  target_band   = 1;      // 0 = 2.4 GHz, 1 = 5 GHz
    uint32_t slot_index    = 0;
    uint32_t channel_mask  = 0xFFFFFFFF;
    uint32_t apply_at_slot = 0;
    uint16_t rc_channels[8]= {1500};
};
#pragma pack(pop)

struct AtomicChannelStats {
    std::atomic<int32_t>  snr_a_x100{1500};
    std::atomic<int32_t>  snr_b_x100{1500};
    std::atomic<uint32_t> rx_ok{0};
    uint32_t slots_used     = 0;
    uint64_t ban_until_slot = 0;
};
inline uint64_t now_us() {
    using namespace std::chrono;
    return duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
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
    const auto table_2g = build_base_hop_table(CHANNELS_2G, seed);
    const auto table_5g = build_base_hop_table(CHANNELS_5G, seed);

    uint8_t active_band = 1;
    auto active_hop_table = table_5g;

    int udp_fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (udp_fd < 0) return;
    int buf_sz = 1024 * 1024;
    setsockopt(udp_fd, SOL_SOCKET, SO_RCVBUF, &buf_sz, sizeof(buf_sz));
    setsockopt(udp_fd, SOL_SOCKET, SO_SNDBUF, &buf_sz, sizeof(buf_sz));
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

    std::thread rx_thread([&]() {
        radio->StartRxLoop([&](const Packet& pkt) {
            if (pkt.RxAtrib.pkt_rpt_type != RX_PACKET_TYPE::NORMAL_RX || pkt.RxAtrib.crc_err) return;

            const size_t fcs_len = pkt.RxAtrib.fcs_present ? 4 : 0;
            if (pkt.Data.size() < sizeof(FpvUplinkFrame) + fcs_len) return;

            const auto* up = reinterpret_cast<const FpvUplinkFrame*>(pkt.Data.data());
            if (up->magic != 0x5550) return;

            uint64_t slot = current_slot_atomic.load();
            last_uplink_slot.store(slot);
            if (up->apply_at_slot > slot) {
                echo_mask.store(up->channel_mask);
                echo_band.store(up->target_band);
                echo_apply_slot.store(up->apply_at_slot);
            }
        });
    });

    constexpr size_t BATCH_SIZE = 4;
    constexpr size_t MAX_FRAME_BYTES = sizeof(FpvRadiotapTx) + sizeof(FpvDownlinkFrame) + MAX_UDP_PAYLOAD;
    std::vector<std::vector<uint8_t>> batch_bufs(BATCH_SIZE, std::vector<uint8_t>(MAX_FRAME_BYTES));
    std::array<TxPacketView, BATCH_SIZE> batch_views{};

    for (size_t i = 0; i < BATCH_SIZE; ++i) {
        auto* r = reinterpret_cast<FpvRadiotapTx*>(batch_bufs[i].data());
        *r = FpvRadiotapTx{};
        r->mcs_index = 3; // MCS 3 SGI + STBC
    }

    const uint64_t t0 = now_us();
    uint64_t last_slot = UINT64_MAX;
    uint8_t current_ch = active_hop_table[0];
    uint32_t active_mask = 0xFFFFFFFF;
    uint16_t seq_num = 0;
    uint32_t video_pkt_seq = 0;
    uint32_t last_beacon_bucket = 99;

    uint64_t last_hb_us = t0;
    uint64_t tx_bytes_sec = 0;
    uint32_t tx_pkts_sec = 0;

    std::cout << "[MASTER] Démarré (Slot 50ms | Batch TX x4 | MCS 3 SGI + STBC)\n";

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
            }
            last_slot = slot;
            last_beacon_bucket = 99;
            now = now_us();
            offset_us = static_cast<uint32_t>((now - t0) % SLOT_DURATION_US);
        }

        // Fenêtre Downlink : 5.0 ms -> 43.0 ms (38 ms continus par slot de 50 ms)
        if (offset_us >= 5000 && offset_us < 43000) {
            size_t batch_count = 0;

            while (batch_count < BATCH_SIZE) {
                uint8_t* buf = batch_bufs[batch_count].data();
                auto* h      = reinterpret_cast<FpvDownlinkFrame*>(buf + sizeof(FpvRadiotapTx));
                uint8_t* pay = buf + sizeof(FpvRadiotapTx) + sizeof(FpvDownlinkFrame);

                ssize_t n = recv(udp_fd, pay, MAX_UDP_PAYLOAD, 0);
                if (n <= 0) break;

                *h = FpvDownlinkFrame{};
                h->seq_ctrl        = (seq_num++ << 4);
                h->band_id         = active_band;
                h->slot_index      = static_cast<uint32_t>(slot);
                h->slot_offset_us  = static_cast<uint16_t>(offset_us);
                h->active_mask     = active_mask;
                h->echo_mask       = echo_mask.load();
                h->echo_band       = echo_band.load();
                h->echo_apply_slot = echo_apply_slot.load();
                h->pkt_seq         = video_pkt_seq++;
                h->payload_len     = static_cast<uint16_t>(n);

                size_t total_len = sizeof(FpvRadiotapTx) + sizeof(FpvDownlinkFrame) + static_cast<size_t>(n);
                batch_views[batch_count] = TxPacketView{buf, total_len};
                batch_count++;

                tx_bytes_sec += static_cast<uint64_t>(n);
                tx_pkts_sec++;

                if (n < 250 && batch_count < BATCH_SIZE) {
                    std::memcpy(batch_bufs[batch_count].data(), buf, total_len);
                    auto* h_dup = reinterpret_cast<FpvDownlinkFrame*>(batch_bufs[batch_count].data() + sizeof(FpvRadiotapTx));
                    h_dup->seq_ctrl = (seq_num++ << 4);
                    batch_views[batch_count] = TxPacketView{batch_bufs[batch_count].data(), total_len};
                    batch_count++;
                }
            }

            if (batch_count > 0) {
                radio->send_packets(batch_views.data(), batch_count);
                std::this_thread::sleep_for(std::chrono::microseconds(350));
            } else {
                uint32_t bucket = offset_us / 10000;
                if (bucket != last_beacon_bucket && offset_us >= 6000 && offset_us < 41000) {
                    uint8_t* buf = batch_bufs[0].data();
                    auto* h = reinterpret_cast<FpvDownlinkFrame*>(buf + sizeof(FpvRadiotapTx));
                    *h = FpvDownlinkFrame{};
                    h->seq_ctrl        = (seq_num++ << 4);
                    h->band_id         = active_band;
                    h->slot_index      = static_cast<uint32_t>(slot);
                    h->slot_offset_us  = static_cast<uint16_t>(offset_us);
                    h->active_mask     = active_mask;
                    h->echo_mask       = echo_mask.load();
                    h->echo_band       = echo_band.load();
                    h->echo_apply_slot = echo_apply_slot.load();
                    h->payload_len     = 0;
                    radio->send_packet(buf, sizeof(FpvRadiotapTx) + sizeof(FpvDownlinkFrame));
                    last_beacon_bucket = bucket;
                }
                std::this_thread::sleep_for(std::chrono::microseconds(100));
            }
        } else {
            std::this_thread::sleep_for(std::chrono::microseconds(150));
        }

        if (now - last_hb_us >= 1000000) {
            uint32_t kbps = static_cast<uint32_t>((tx_bytes_sec * 8) / 1000);
            std::cout << "[HB MASTER] " << (active_band == 1 ? "5GHz" : "2.4GHz")
                      << " | CH:" << static_cast<int>(current_ch)
                      << " | Mask:0x" << std::hex << active_mask << std::dec
                      << " | TX:" << kbps << " kbps (" << tx_pkts_sec << " pkt/s)\n";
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
    const auto table_2g = build_base_hop_table(CHANNELS_2G, seed);
    const auto table_5g = build_base_hop_table(CHANNELS_5G, seed);

    uint8_t active_band = 1;
    auto active_hop_table = table_5g;

    std::vector<uint8_t> scan_list = CHANNELS_5G;
    scan_list.insert(scan_list.end(), CHANNELS_2G.begin(), CHANNELS_2G.end());

    int udp_fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (udp_fd < 0) return;
    int buf_sz = 1024 * 1024;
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
                if (std::abs(diff) < 5000) {
                    master_t0_est.store(prev + (diff / 8));
                } else {
                    master_t0_est.store(est_t0);
                }
                last_rx_slot.store(hdr->slot_index);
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
                st.snr_a_x100.store((old_a * 85 + snr_a * 1500) / 100);
                st.snr_b_x100.store((old_b * 85 + snr_b * 1500) / 100);
            }
            st.rx_ok.fetch_add(1);

            if (hdr->payload_len > 0) {
                if (has_video_seq && hdr->pkt_seq > last_video_seq + 1) {
                    rx_lost_sec.fetch_add(hdr->pkt_seq - last_video_seq - 1);
                }
                last_video_seq = hdr->pkt_seq;
                has_video_seq = true;

                const uint8_t* video_ptr = pkt.Data.data() + sizeof(FpvDownlinkFrame);
                sendto(udp_fd, video_ptr, hdr->payload_len, 0,
                       reinterpret_cast<sockaddr*>(&gs_addr), sizeof(gs_addr));
                rx_bytes_sec.fetch_add(hdr->payload_len);
                rx_pkts_sec.fetch_add(1);
            }
        });
    });
    std::vector<uint8_t> uplink_buf(sizeof(FpvRadiotapTx) + sizeof(FpvUplinkFrame));
    auto* up_rtap = reinterpret_cast<FpvRadiotapTx*>(uplink_buf.data());
    auto* up_hdr  = reinterpret_cast<FpvUplinkFrame*>(uplink_buf.data() + sizeof(FpvRadiotapTx));
    *up_rtap = FpvRadiotapTx{};
    up_rtap->mcs_index = 1; // MCS 1 SGI + STBC pour le lien de contrôle montant

    uint64_t last_slot = UINT64_MAX;
    uint32_t active_mask = 0xFFFFFFFF;
    uint32_t pending_mask = 0xFFFFFFFF;
    uint8_t  pending_band = 1;
    uint32_t pending_apply_slot = 0;
    bool uplink_sent_this_slot = false;
    size_t scan_idx = 0;
    uint64_t last_scan_us = now_us();
    uint64_t last_hb_us = last_scan_us;

    std::cout << "[SLAVE] Recherche sur les 37 canaux (5GHz + 2.4GHz)...\n";

    while (g_running.load()) {
        uint64_t now = now_us();

        if (locked.load()) {
            int64_t synced_elapsed = static_cast<int64_t>(now) - master_t0_est.load();
            if (synced_elapsed < 0) synced_elapsed = 0;
            uint64_t slot = static_cast<uint64_t>(synced_elapsed) / SLOT_DURATION_US;
            uint32_t offset_us = static_cast<uint32_t>(synced_elapsed % SLOT_DURATION_US);

            if (slot != last_slot) {
                if (last_slot != UINT64_MAX) {
                    auto& st = afh_stats[current_ch.load()];
                    st.slots_used++;
                    if (st.slots_used >= 8) {
                        float sa = st.snr_a_x100.load() / 100.0f;
                        float sb = st.snr_b_x100.load() / 100.0f;
                        float eff_snr = 10.0f * std::log10(std::pow(10.0f, sa / 10.0f) + std::pow(10.0f, sb / 10.0f));
                        uint32_t ok_cnt = st.rx_ok.exchange(0);

                        if (ok_cnt == 0 || eff_snr < MIN_SAFE_SNR_DB) {
                            st.ban_until_slot = slot + 120;
                            st.snr_a_x100.store(static_cast<int32_t>((MIN_SAFE_SNR_DB + 2.0f) * 100));
                            st.snr_b_x100.store(static_cast<int32_t>((MIN_SAFE_SNR_DB + 2.0f) * 100));
                        }
                        st.slots_used = 0;
                    }
                }

                bool table_dirty = false;
                bool confirmed = (pending_apply_slot != 0 &&
                                  rx_echo_mask.load() == pending_mask &&
                                  rx_echo_band.load() == pending_band &&
                                  rx_echo_apply_slot.load() == pending_apply_slot);

                if (pending_apply_slot != 0) {
                    if (slot == pending_apply_slot - 1 && !confirmed) {
                        pending_apply_slot = 0;
                        pending_mask = active_mask;
                        pending_band = active_band;
                    } else if (slot >= pending_apply_slot && confirmed) {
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
                    (slot - last_rx_slot.load() > SLAVE_ROLLBACK_SLOTS)) {
                    active_band = 1;
                    active_mask = 0xFFFFFFFF;
                    pending_apply_slot = 0;
                    table_dirty = true;
                }

                if (table_dirty) {
                    const auto& base_tbl = (active_band == 0) ? table_2g : table_5g;
                    active_hop_table = apply_channel_mask(base_tbl, get_band_channels(active_band), active_mask);
                }

                if (slot > last_rx_slot.load() + 15) {
                    locked.store(false);
                    active_band = 1;
                    active_mask = 0xFFFFFFFF;
                    active_hop_table = table_5g;
                    scan_idx = 0;
                    last_slot = UINT64_MAX;
                    has_video_seq = false;
                    radio->FastRetune(scan_list[0], true);
                    current_ch.store(scan_list[0]);
                    last_scan_us = now;
                    continue;
                }

                uint8_t target_ch = active_hop_table[slot % active_hop_table.size()];
                if (target_ch != current_ch.load()) {
                    radio->FastRetune(target_ch, true);
                    current_ch.store(target_ch);
                }

                last_slot = slot;
                uplink_sent_this_slot = false;
            }

            // Fenêtre Uplink TDD : 44.0 ms -> 47.0 ms
            if (offset_us >= 44000 && offset_us <= 47000 && !uplink_sent_this_slot) {
                const auto& band_chs = get_band_channels(active_band);
                uint32_t new_mask = 0;
                size_t active_cnt = 0;
                for (size_t i = 0; i < band_chs.size() && i < 32; ++i) {
                    if (slot >= afh_stats[band_chs[i]].ban_until_slot) {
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
                    uint32_t lead = (next_band != active_band) ? 10 : 6;
                    pending_apply_slot = static_cast<uint32_t>(slot + lead);
                }

                *up_hdr = FpvUplinkFrame{};
                up_hdr->target_band   = (pending_apply_slot != 0) ? pending_band : active_band;
                up_hdr->slot_index    = static_cast<uint32_t>(slot);
                up_hdr->channel_mask  = (pending_apply_slot != 0) ? pending_mask : active_mask;
                up_hdr->apply_at_slot = pending_apply_slot;

                radio->send_packet(uplink_buf.data(), uplink_buf.size());
                uplink_sent_this_slot = true;
            }
        } else {
            uint64_t dwell_us = (scan_idx == 0) ? (SLOT_DURATION_US * 3) : (SLOT_DURATION_US * 2);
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
                      << " | SNR:" << static_cast<int>(snr_a) << "/" << static_cast<int>(snr_b) << " dB"
                      << " | RX:" << kbps << " kbps (" << pkts << " ok / " << lost << " lost = "
                      << static_cast<int>(loss_pct * 10) / 10.0f << "%)\n";
            last_hb_us = now;
        }

        std::this_thread::sleep_for(std::chrono::microseconds(250));
    }

    radio->StopRxLoop();
    rx_thread.join();
    close(udp_fd);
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
    libusb_device_handle* handle = libusb_open_device_with_vid_pid(ctx, TARGET_VID, TARGET_PID);
    if (!handle) {
        std::cerr << "[ERREUR] Dongle 0b05:17d2 introuvable.\n";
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

    // Activation de l'agrégation USB TX (bulk-OUT packing)
    devourer::DeviceConfig dev_cfg{};
    dev_cfg.tx.usb_agg_max = 8;

    WiFiDriver driver(logger);
    auto radio = driver.CreateRadio(handle, ctx, nullptr, dev_cfg);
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
    radio->SetCcaMode(true);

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

