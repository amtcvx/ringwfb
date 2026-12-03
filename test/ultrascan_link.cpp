/*
Compilation :
g++ -std=c++20 -O3 -march=native -flto ultrascan_link.cpp -I../devourer/src -L../devourer/build -ldevourer -lusb-1.0 -lpthread -o ultrascan_link

Lancement Master (TX + Scan + Auto-MCS + Auto-Switch) :
./ultrascan_link tx [canal_initial] [index_usb]

Lancement Receiver (RX + Télémétrie RSSI + Suivi auto) :
./ultrascan_link rx [canal_initial] [index_usb]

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
constexpr std::array<int, NUM_5G_CHANNELS> CHANNELS_5G = {
    36, 40, 44, 48, 52, 56, 60, 64,
    100, 104, 108, 112, 116, 120, 124, 128, 132, 136, 140, 144,
    149, 153, 157, 161, 165
};

enum class LinkMsgType : uint8_t {
    VIDEO_DATA  = 0x01,
    RX_FEEDBACK = 0x02,
    CHAN_SWITCH = 0xFF
};

#pragma pack(push, 1)
struct RadiotapHeader {
    uint8_t  it_version = 0;
    uint8_t  it_pad = 0;
    uint16_t it_len = 8;
    uint32_t it_present = 0;
};

struct Ieee80211Header {
    uint16_t frame_control = 0x0008;  // Data frame
    uint16_t duration = 0;
    uint8_t  addr1[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF}; // Broadcast
    uint8_t  addr2[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55}; // Source MAC
    uint8_t  addr3[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55}; // BSSID
    uint16_t seq_ctrl = 0;
};

struct LinkControlHeader {
    uint8_t msg_type;       // LinkMsgType
    uint8_t target_channel; // Canal actif ou futur canal cible
    uint8_t metric;         // Master->RX : MCS actuel | RX->Master : RSSI mesuré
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

inline void apply_ht_mcs_20mhz(std::unique_ptr<IRadio>& dev, uint8_t mcs) {
    devourer::TxMode tx_mode{};
    tx_mode.mode = devourer::TxMode::Mode::HT;
    tx_mode.ht_mcs = mcs;
    tx_mode.bw_mhz = 20;
    tx_mode.sgi = true;
    tx_mode.ldpc = true;
    tx_mode.stbc = true;
    dev->SetTxMode(tx_mode);
}

inline uint8_t compute_target_mcs(int rssi) {
    if (rssi <= 0)  return 3; // Valeur par défaut avant réception télémétrie
    if (rssi < 35)  return 1; // 14.4 Mbps
    if (rssi < 50)  return 2; // 21.7 Mbps
    if (rssi < 65)  return 3; // 28.9 Mbps
    if (rssi < 80)  return 4; // 43.3 Mbps
    return 5;                 // 57.8 Mbps
}
// ============================================================================
// MODE MASTER : Émission vidéo + Auto-MCS 20 MHz + Micro-scan TDM
// ============================================================================
int run_master_tx(std::unique_ptr<IRadio>& dev, IRtlRadio* rtl, uint8_t initial_ch) {
    std::atomic<uint8_t> active_channel{initial_ch};
    std::atomic<uint8_t> current_mcs{3};
    std::atomic<int> peer_rssi{0};
    std::atomic<int64_t> last_feedback_ms{0};

    auto now_ms = []() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    };

    dev->InitWrite(SelectedChannel{
        .Channel = initial_ch,
        .ChannelOffset = 0,
        .ChannelWidth = CHANNEL_WIDTH_20
    });
    dev->SetCcaMode(true);
    apply_ht_mcs_20mhz(dev, current_mcs.load());

    std::thread rx_fb_worker([&]() {
        dev->StartRxLoop([&](const Packet& pkt) {
            if (pkt.RxAtrib.pkt_rpt_type != RX_PACKET_TYPE::NORMAL_RX || pkt.RxAtrib.crc_err) return;
            size_t len = pkt.Data.size();
            if (pkt.RxAtrib.fcs_present && len >= 4) len -= 4;
            if (len < sizeof(Ieee80211Header) + sizeof(LinkControlHeader)) return;

            const auto* dot11 = reinterpret_cast<const Ieee80211Header*>(pkt.Data.data());
            if (std::memcmp(dot11->addr2, LINK_MAC.data(), 6) != 0) return;

            const auto* lhdr = reinterpret_cast<const LinkControlHeader*>(pkt.Data.data() + sizeof(Ieee80211Header));
            if (lhdr->msg_type == static_cast<uint8_t>(LinkMsgType::RX_FEEDBACK)) {
                peer_rssi.store(lhdr->metric, std::memory_order_relaxed);
                last_feedback_ms.store(now_ms(), std::memory_order_relaxed);
            }
        });
    });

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
    std::atomic<bool> clear_retry_flag{false};

    std::thread tx_thread([&]() {
        std::array<uint8_t, 1600> frame_buf{};
        std::deque<DelayedPacket> retry_queue;
        RadiotapHeader rtap{};
        Ieee80211Header dot11{};
        LinkControlHeader link_hdr{};
        std::memcpy(dot11.addr2, LINK_MAC.data(), 6);
        std::memcpy(dot11.addr3, LINK_MAC.data(), 6);

        uint16_t seq_num = 0;
        constexpr size_t hdr_size = sizeof(RadiotapHeader) + sizeof(Ieee80211Header) + sizeof(LinkControlHeader);
        std::memcpy(frame_buf.data(), &rtap, sizeof(RadiotapHeader));
        auto last_heartbeat = std::chrono::steady_clock::now();

        while (g_running.load(std::memory_order_relaxed)) {
            if (clear_retry_flag.exchange(false, std::memory_order_relaxed)) {
                retry_queue.clear();
            }

            auto now = std::chrono::steady_clock::now();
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

            ssize_t n = recv(udp_fd, frame_buf.data() + hdr_size, frame_buf.size() - hdr_size, 0);
            if (n <= 0) {
                auto now_hb = std::chrono::steady_clock::now();
                if (now_hb - last_heartbeat >= 100ms) {
                    last_heartbeat = now_hb;
                    dot11.seq_ctrl = (seq_num++ & 0x0FFF) << 4;
                    link_hdr.msg_type = static_cast<uint8_t>(LinkMsgType::CHAN_SWITCH);
                    link_hdr.target_channel = active_channel.load(std::memory_order_relaxed);
                    link_hdr.metric = current_mcs.load(std::memory_order_relaxed);

                    std::memcpy(frame_buf.data() + sizeof(RadiotapHeader), &dot11, sizeof(Ieee80211Header));
                    std::memcpy(frame_buf.data() + sizeof(RadiotapHeader) + sizeof(Ieee80211Header),
                                &link_hdr, sizeof(LinkControlHeader));

                    std::lock_guard<std::mutex> lk(radio_mtx);
                    dev->send_packet(frame_buf.data(), hdr_size);
                }
                continue;
            }

            last_heartbeat = std::chrono::steady_clock::now();
            const size_t total_len = hdr_size + static_cast<size_t>(n);
            dot11.seq_ctrl = (seq_num++ & 0x0FFF) << 4;
            link_hdr.msg_type = static_cast<uint8_t>(LinkMsgType::VIDEO_DATA);
            link_hdr.target_channel = active_channel.load(std::memory_order_relaxed);
            link_hdr.metric = current_mcs.load(std::memory_order_relaxed);

            std::memcpy(frame_buf.data() + sizeof(RadiotapHeader), &dot11, sizeof(Ieee80211Header));
            std::memcpy(frame_buf.data() + sizeof(RadiotapHeader) + sizeof(Ieee80211Header),
                        &link_hdr, sizeof(LinkControlHeader));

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
    std::array<std::array<float, NUM_5G_CHANNELS>, NUM_5G_CHANNELS> penalty_matrix{};
    for (size_t i = 0; i < NUM_5G_CHANNELS; ++i) {
        int fi = channel_to_freq_mhz(CHANNELS_5G[i]);
        for (size_t j = 0; j < NUM_5G_CHANNELS; ++j) {
            if (i == j) continue;
            int df = std::abs(fi - channel_to_freq_mhz(CHANNELS_5G[j]));
            if (df <= 20) penalty_matrix[i][j] = 0.50f;
            else if (df <= 40) penalty_matrix[i][j] = 0.15f;
            else if (df <= 80) penalty_matrix[i][j] = 0.03f;
        }
    }

    std::array<ScanResult, NUM_5G_CHANNELS> state{};
    std::array<float, NUM_5G_CHANNELS> ema_scores{};
    for (size_t i = 0; i < NUM_5G_CHANNELS; ++i) {
        state[i] = ScanResult{CHANNELS_5G[i], 0.0f, 0.0f};
    }

    std::cout << "[MASTER TX] Demarrage sur CH" << static_cast<int>(initial_ch)
              << " (20 MHz | Auto-MCS | Auto-Switch actifs)...\n";

    size_t probe_idx = 0;
    uint64_t step = 0;
    int cooldown_cycles = 2;
    int mcs_up_streak = 0;

    while (g_running.load(std::memory_order_relaxed)) {
        std::this_thread::sleep_for(150ms);
        if (!g_running.load(std::memory_order_relaxed)) break;

        int fb_age = static_cast<int>(now_ms() - last_feedback_ms.load(std::memory_order_relaxed));
        int rssi_val = (fb_age < 1000) ? peer_rssi.load(std::memory_order_relaxed) : 0;
        uint8_t cur_mcs = current_mcs.load(std::memory_order_relaxed);
        uint8_t desired_mcs = compute_target_mcs(rssi_val);

        if (desired_mcs < cur_mcs) {
            mcs_up_streak = 0;
            std::lock_guard<std::mutex> lk(radio_mtx);
            apply_ht_mcs_20mhz(dev, desired_mcs);
            current_mcs.store(desired_mcs, std::memory_order_relaxed);
            std::cout << ">>> [AUTO-MCS] Baisse rapide : MCS " << static_cast<int>(cur_mcs)
                      << " -> MCS " << static_cast<int>(desired_mcs) << " (RSSI=" << rssi_val << ") <<<\n";
        } else if (desired_mcs > cur_mcs) {
            if (++mcs_up_streak >= 10) {
                mcs_up_streak = 0;
                uint8_t next_mcs = cur_mcs + 1;
                std::lock_guard<std::mutex> lk(radio_mtx);
                apply_ht_mcs_20mhz(dev, next_mcs);
                current_mcs.store(next_mcs, std::memory_order_relaxed);
                std::cout << ">>> [AUTO-MCS] Montee : MCS " << static_cast<int>(cur_mcs)
                          << " -> MCS " << static_cast<int>(next_mcs) << " (RSSI=" << rssi_val << ") <<<\n";
            }
        } else {
            mcs_up_streak = 0;
        }

        int probe_ch = CHANNELS_5G[probe_idx];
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
        ema_scores[probe_idx] = (step < NUM_5G_CHANNELS) ? score : (0.70f * ema_scores[probe_idx] + 0.30f * score);

        probe_idx = (probe_idx + 1) % NUM_5G_CHANNELS;
        step++;

        if (probe_idx == 0) {
            std::array<ScanResult, NUM_5G_CHANNELS> results = state;
            float current_ch_cost = 999999.0f;

            for (size_t i = 0; i < NUM_5G_CHANNELS; ++i) {
                float self_e = 0.6f * results[i].score + 0.4f * ema_scores[i];
                float pen = 0.0f;
                for (size_t j = 0; j < NUM_5G_CHANNELS; ++j) {
                    pen += std::max(state[j].score, ema_scores[j]) * penalty_matrix[i][j];
                }
                results[i].total_cost = self_e + pen;
                if (results[i].channel == cur_ch) current_ch_cost = results[i].total_cost;
            }

            std::partial_sort(results.begin(), results.begin() + 3, results.end(),
                [](const auto& a, const auto& b) { return a.total_cost < b.total_cost; });

            uint64_t pkts = tx_packets.exchange(0);
            uint64_t kbps = (tx_bytes.exchange(0) * 8) / 3750;

            std::cout << "[MASTER CH" << static_cast<int>(cur_ch)
                      << " | MCS" << static_cast<int>(current_mcs.load())
                      << " | RSSI_RX:" << rssi_val
                      << " | " << (pkts / 4) << " pkt/s | " << kbps << " kbps] Top 3 : ";
            for (size_t i = 0; i < 3; ++i) {
                std::cout << "CH" << results[i].channel
                          << "(c=" << static_cast<int>(std::round(results[i].total_cost)) << ") ";
            }
            std::cout << "\n";

            if (cooldown_cycles > 0) {
                cooldown_cycles--;
            } else if (results[0].channel != cur_ch &&
                       results[0].total_cost < current_ch_cost * 0.75f &&
                       (current_ch_cost - results[0].total_cost) > 15.0f) {

                uint8_t next_ch = static_cast<uint8_t>(results[0].channel);
                std::cout << ">>> [MASTER] BASCULEMENT SYNCHRONISE : CH"
                          << static_cast<int>(cur_ch) << " -> CH" << static_cast<int>(next_ch) << " <<<\n";

                std::array<uint8_t, sizeof(RadiotapHeader) + sizeof(Ieee80211Header) + sizeof(LinkControlHeader)> ctrl_pkt{};
                RadiotapHeader rtap{};
                Ieee80211Header dot11{};
                std::memcpy(dot11.addr2, LINK_MAC.data(), 6);
                std::memcpy(dot11.addr3, LINK_MAC.data(), 6);
                LinkControlHeader lhdr{static_cast<uint8_t>(LinkMsgType::CHAN_SWITCH), next_ch, current_mcs.load()};

                std::memcpy(ctrl_pkt.data(), &rtap, sizeof(RadiotapHeader));
                std::memcpy(ctrl_pkt.data() + sizeof(RadiotapHeader), &dot11, sizeof(Ieee80211Header));
                std::memcpy(ctrl_pkt.data() + sizeof(RadiotapHeader) + sizeof(Ieee80211Header), &lhdr, sizeof(LinkControlHeader));

                {
                    std::lock_guard<std::mutex> lk(radio_mtx);
                    for (int b = 0; b < 12; ++b) {
                        dev->send_packet(ctrl_pkt.data(), ctrl_pkt.size());
                        precise_wait_us(1000);
                    }
                    dev->SetMonitorChannel(SelectedChannel{
                        .Channel = next_ch,
                        .ChannelOffset = 0,
                        .ChannelWidth = CHANNEL_WIDTH_20
                    });
                    active_channel.store(next_ch, std::memory_order_relaxed);
                    clear_retry_flag.store(true, std::memory_order_relaxed);
                }
                cooldown_cycles = 2;
            }
        }
    }

    dev->StopRxLoop();
    if (rx_fb_worker.joinable()) rx_fb_worker.join();
    if (tx_thread.joinable()) tx_thread.join();
    close(udp_fd);
    return 0;
}
// ============================================================================
// MODE RECEIVER : Suivi dynamique + Retour Télémétrie RSSI + Balayage
// ============================================================================
int run_receiver_rx(std::unique_ptr<IRadio>& dev, uint8_t initial_channel) {
    int udp_fd = socket(AF_INET, SOCK_DGRAM, 0);
    int sndbuf = 1024 * 1024;
    setsockopt(udp_fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));

    sockaddr_in dest_addr{};
    dest_addr.sin_family = AF_INET;
    dest_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    dest_addr.sin_port = htons(UDP_RX_PORT);

    std::atomic<uint8_t> current_rx_ch{initial_channel};
    std::atomic<uint8_t> requested_rx_ch{initial_channel};
    std::atomic<uint8_t> master_mcs{3};
    std::atomic<uint64_t> rx_unique_pkts{0};
    std::atomic<uint64_t> rx_dup_pkts{0};
    std::atomic<uint64_t> rx_bytes{0};
    std::atomic<int> last_rssi{0};
    std::atomic<int64_t> last_valid_rx_ms{0};

    auto now_ms = []() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    };
    last_valid_rx_ms.store(now_ms(), std::memory_order_relaxed);

    std::array<uint32_t, 4096> seen_gen{};
    uint32_t current_gen = 1;
    uint16_t last_seq = 0xFFFF;

    auto packet_callback = [&](const Packet& pkt) {
        if (pkt.RxAtrib.pkt_rpt_type != RX_PACKET_TYPE::NORMAL_RX) return;
        if (pkt.RxAtrib.crc_err) return;

        size_t total_len = pkt.Data.size();
        if (pkt.RxAtrib.fcs_present && total_len >= 4) total_len -= 4;
        if (total_len < sizeof(Ieee80211Header) + sizeof(LinkControlHeader)) return;

        const uint8_t* raw = pkt.Data.data();
        const auto* dot11 = reinterpret_cast<const Ieee80211Header*>(raw);
        if (std::memcmp(dot11->addr2, LINK_MAC.data(), 6) != 0) return;

        const auto* lhdr = reinterpret_cast<const LinkControlHeader*>(raw + sizeof(Ieee80211Header));
        if (lhdr->msg_type != static_cast<uint8_t>(LinkMsgType::VIDEO_DATA) &&
            lhdr->msg_type != static_cast<uint8_t>(LinkMsgType::CHAN_SWITCH)) {
            return;
        }

        last_valid_rx_ms.store(now_ms(), std::memory_order_relaxed);
        if (pkt.RxAtrib.physt) {
            int rssi = std::max(pkt.RxAtrib.rssi[0], pkt.RxAtrib.rssi[1]);
            if (rssi > 0) last_rssi.store(rssi, std::memory_order_relaxed);
        }
        if (lhdr->metric <= 7) {
            master_mcs.store(lhdr->metric, std::memory_order_relaxed);
        }

        uint8_t cur = current_rx_ch.load(std::memory_order_relaxed);
        if (lhdr->target_channel >= 36 && lhdr->target_channel <= 165 && lhdr->target_channel != cur) {
            requested_rx_ch.store(lhdr->target_channel, std::memory_order_relaxed);
        }
        if (lhdr->msg_type == static_cast<uint8_t>(LinkMsgType::CHAN_SWITCH)) {
            return;
        }

        uint16_t seq = (dot11->seq_ctrl >> 4) & 0x0FFF;
        if (last_seq != 0xFFFF && last_seq > 3500 && seq < 500) current_gen++;
        if (seen_gen[seq] == current_gen) {
            rx_dup_pkts.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        seen_gen[seq] = current_gen;
        last_seq = seq;

        constexpr size_t full_hdr = sizeof(Ieee80211Header) + sizeof(LinkControlHeader);
        if (total_len > full_hdr) {
            const uint8_t* payload = raw + full_hdr;
            size_t payload_len = total_len - full_hdr;
            sendto(udp_fd, payload, payload_len, 0,
                   reinterpret_cast<const sockaddr*>(&dest_addr), sizeof(dest_addr));
            rx_unique_pkts.fetch_add(1, std::memory_order_relaxed);
            rx_bytes.fetch_add(payload_len, std::memory_order_relaxed);
        }
    };

    std::cout << "[RECEIVER RX] Ecoute sur CH" << static_cast<int>(initial_channel)
              << " -> Sortie UDP :" << UDP_RX_PORT << " (20 MHz | Telemetrie MCS active)...\n";

    std::thread rx_worker([&]() {
        dev->Init(packet_callback, SelectedChannel{
            .Channel = initial_channel,
            .ChannelOffset = 0,
            .ChannelWidth = CHANNEL_WIDTH_20
        });
    });

    std::this_thread::sleep_for(200ms);
    dev->SetCcaMode(true);
    apply_ht_mcs_20mhz(dev, 1);

    std::array<uint8_t, sizeof(RadiotapHeader) + sizeof(Ieee80211Header) + sizeof(LinkControlHeader)> fb_pkt{};
    RadiotapHeader rtap{};
    Ieee80211Header dot11{};
    std::memcpy(dot11.addr2, LINK_MAC.data(), 6);
    std::memcpy(dot11.addr3, LINK_MAC.data(), 6);
    std::memcpy(fb_pkt.data(), &rtap, sizeof(RadiotapHeader));
    std::memcpy(fb_pkt.data() + sizeof(RadiotapHeader), &dot11, sizeof(Ieee80211Header));

    size_t scan_idx = 0;
    auto last_log = std::chrono::steady_clock::now();
    auto last_fb_send = std::chrono::steady_clock::now();

    while (g_running.load(std::memory_order_relaxed)) {
        std::this_thread::sleep_for(5ms);

        uint8_t cur = current_rx_ch.load(std::memory_order_relaxed);
        uint8_t req = requested_rx_ch.load(std::memory_order_relaxed);
        int64_t silence_ms = now_ms() - last_valid_rx_ms.load(std::memory_order_relaxed);

        if (req != cur) {
            std::cout << ">>> [RECEIVER] SUIVI CANAL : CH" << static_cast<int>(cur)
                      << " -> CH" << static_cast<int>(req) << " <<<\n";
            dev->SetMonitorChannel(SelectedChannel{
                .Channel = req,
                .ChannelOffset = 0,
                .ChannelWidth = CHANNEL_WIDTH_20
            });
            current_rx_ch.store(req, std::memory_order_relaxed);
            last_valid_rx_ms.store(now_ms(), std::memory_order_relaxed);
        } else if (silence_ms > 1500) {
            uint8_t seek_ch = static_cast<uint8_t>(CHANNELS_5G[scan_idx]);
            scan_idx = (scan_idx + 1) % NUM_5G_CHANNELS;
            dev->SetMonitorChannel(SelectedChannel{
                .Channel = seek_ch,
                .ChannelOffset = 0,
                .ChannelWidth = CHANNEL_WIDTH_20
            });
            current_rx_ch.store(seek_ch, std::memory_order_relaxed);
            requested_rx_ch.store(seek_ch, std::memory_order_relaxed);
            std::this_thread::sleep_for(120ms);
        }

        auto now = std::chrono::steady_clock::now();
        if (silence_ms < 500 && (now - last_fb_send >= 100ms)) {
            last_fb_send = now;
            LinkControlHeader lhdr{
                static_cast<uint8_t>(LinkMsgType::RX_FEEDBACK),
                cur,
                static_cast<uint8_t>(std::clamp(last_rssi.load(std::memory_order_relaxed), 0, 255))
            };
            std::memcpy(fb_pkt.data() + sizeof(RadiotapHeader) + sizeof(Ieee80211Header),
                        &lhdr, sizeof(LinkControlHeader));
            dev->send_packet(fb_pkt.data(), fb_pkt.size());
        }

        if (now - last_log >= 1s) {
            last_log = now;
            uint64_t uniq = rx_unique_pkts.exchange(0);
            uint64_t dups = rx_dup_pkts.exchange(0);
            uint64_t kbps = (rx_bytes.exchange(0) * 8) / 1000;
            int rssi = last_rssi.load(std::memory_order_relaxed);

            std::cout << "[RX CH" << static_cast<int>(current_rx_ch.load())
                      << (silence_ms < 500 ? " | LIE" : " | RECHERCHE")
                      << " | MCS" << static_cast<int>(master_mcs.load())
                      << "] Utiles: " << uniq << " pkt/s | Doublons: " << dups
                      << " pkt/s | Debit: " << kbps << " kbps | RSSI: " << rssi << "\n";
        }
    }

    dev->StopRxLoop();
    if (rx_worker.joinable()) rx_worker.join();
    dev->Stop();
    close(udp_fd);
    return 0;
}

libusb_device_handle* open_adapter_by_index(libusb_context* ctx, uint16_t vid, uint16_t pid, int target_idx) {
    libusb_device** list = nullptr;
    ssize_t cnt = libusb_get_device_list(ctx, &list);
    libusb_device_handle* found_handle = nullptr;
    int match_idx = 0;

    for (ssize_t i = 0; i < cnt; ++i) {
        libusb_device_descriptor desc{};
        if (libusb_get_device_descriptor(list[i], &desc) == 0 &&
            desc.idVendor == vid && desc.idProduct == pid) {
            if (match_idx == target_idx) {
                libusb_open(list[i], &found_handle);
                break;
            }
            match_idx++;
        }
    }
    if (list) libusb_free_device_list(list, 1);
    return found_handle;
}

int main(int argc, char* argv[]) {
    if (argc < 2) {
        std::cerr << "Usage : " << argv[0] << " <tx|rx> [canal_5ghz] [index_usb]\n";
        return 1;
    }

    std::string mode = argv[1];
    uint8_t channel = (argc >= 3) ? static_cast<uint8_t>(std::stoi(argv[2])) : 140;
    int usb_index = (argc >= 4) ? std::stoi(argv[3]) : 0;

    std::signal(SIGINT, handle_sigint);
    std::signal(SIGTERM, handle_sigint);

    UsbSession usb;
    if (libusb_init(&usb.ctx) < 0) return 1;

    usb.handle = open_adapter_by_index(usb.ctx, 0x0b05, 0x17d2, usb_index);
    if (!usb.handle) {
        std::cerr << "Adaptateur 0b05:17d2 (index " << usb_index << ") introuvable\n";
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

    int ret = 0;
    if (mode == "tx") {
        ret = run_master_tx(dev, rtl, channel);
        dev->Stop();
    } else if (mode == "rx") {
        ret = run_receiver_rx(dev, channel);
    } else {
      std::cerr << "Mode invalide : " << mode << "\n";
      ret = 1;
    }
    std::cout << "\nArret propre...\n";
    dev.reset();
    return ret;
}
