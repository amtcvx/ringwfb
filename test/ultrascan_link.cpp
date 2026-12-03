/*
Compilation :
g++ -std=c++20 -O3 -march=native -flto ultrascan_link.cpp -I../devourer/src -L../devourer/build -ldevourer -lusb-1.0 -lpthread -o ultrascan_link

Lancement Master (TX + Scan + Auto-MCS + Auto-Switch) :
./ultrascan_link tx [canal_initial] [index_usb]

Lancement Receiver (RX + Télémétrie RSSI + Suivi auto) :
./ultrascan_link rx [canal_initial] [index_usb]

--- Pipelines GStreamer TX (Émetteur H.264 basse latence et robuste) ---

Option 1 : Caméra USB (V4L2)
gst-launch-1.0 v4l2src device=/dev/video0 ! \
  videoconvert ! video/x-raw,format=I420,width=640,height=480,framerate=30/1 ! \
  x264enc tune=zerolatency speed-preset=ultrafast bitrate=2000 key-int-max=15 vbv-bufsize=500 ! \
  rtph264pay config-interval=1 pt=96 mtu=1300 ! \
  udpsink host=127.0.0.1 port=5600 sync=false

Option 2 : Mire de test (720p30)
gst-launch-1.0 -e videotestsrc is-live=true pattern=ball ! \
  video/x-raw,width=1280,height=720,framerate=30/1,format=I420 ! \
  x264enc tune=zerolatency speed-preset=ultrafast bitrate=2000 key-int-max=15 vbv-bufsize=500 ! \
  rtph264pay config-interval=1 pt=96 mtu=1300 ! \
  udpsink host=127.0.0.1 port=5600 sync=false

--- Pipeline GStreamer RX (Récepteur H.264 + JitterBuffer) ---
gst-launch-1.0 udpsrc port=5601 caps="application/x-rtp,media=video,clock-rate=90000,encoding-name=H264,payload=96" ! \
  rtpjitterbuffer latency=40 drop-on-latency=true ! \
  rtph264depay ! h264parse ! avdec_h264 ! \
  videoconvert ! autovideosink sync=false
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
#include <poll.h>
#include <libusb-1.0/libusb.h>

#include "WiFiDriver.h"
#include "DeviceConfig.h"
#include "IRadio.h"
#include "IRtlRadio.h"
#include "RxPacket.h"

using namespace std::chrono_literals;

constexpr size_t NUM_5G_CHANNELS = 25;
constexpr int64_t PLL_SETTLE_US = 250;
constexpr int64_t PLL_RETURN_SETTLE_US = 450;
constexpr int64_t DWELL_TIME_US = 1000;
constexpr uint16_t UDP_TX_PORT = 5600;
constexpr uint16_t UDP_RX_PORT = 5601;
constexpr size_t MAX_FRAME_SIZE = 1600;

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

constexpr size_t FULL_TX_HDR_SIZE = sizeof(RadiotapHeader) + sizeof(Ieee80211Header) + sizeof(LinkControlHeader);
constexpr size_t FULL_RX_HDR_SIZE = sizeof(Ieee80211Header) + sizeof(LinkControlHeader);

struct ScanResult {
    int channel;
    float score;
    float total_cost;
};

struct DelayedPacket {
    std::chrono::steady_clock::time_point send_at;
    size_t len;
    std::array<uint8_t, MAX_FRAME_SIZE> data;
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
static std::atomic<bool> g_scanning{false};

void handle_sigint(int) { g_running.store(false, std::memory_order_relaxed); }

inline int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

inline void precise_wait_us(int64_t us) {
    if (us <= 0) return;
    auto target = std::chrono::steady_clock::now() + std::chrono::microseconds(us);
    if (us > 300) {
        std::this_thread::sleep_for(std::chrono::microseconds(us - 200));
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

inline bool is_valid_5g_channel(uint8_t ch) {
    for (int c : CHANNELS_5G) {
        if (c == ch) return true;
    }
    return false;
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

inline uint8_t compute_target_mcs_hysteresis(int rssi, uint8_t current_mcs) {
    if (rssi <= 0) return 3;

    switch (current_mcs) {
        case 1:
            return (rssi >= 38) ? 2 : 1;
        case 2:
            if (rssi < 33) return 1;
            if (rssi >= 53) return 3;
            return 2;
        case 3:
            if (rssi < 48) return 2;
            if (rssi >= 68) return 4;
            return 3;
        case 4:
            if (rssi < 63) return 3;
            if (rssi >= 83) return 5;
            return 4;
        case 5:
            return (rssi < 75) ? 4 : 5;
        default:
            return 3;
    }
}

inline void build_control_frame(uint8_t* buf, uint16_t seq, LinkMsgType type, uint8_t channel, uint8_t metric) {
    RadiotapHeader rtap{};
    Ieee80211Header dot11{};
    std::memcpy(dot11.addr2, LINK_MAC.data(), 6);
    std::memcpy(dot11.addr3, LINK_MAC.data(), 6);
    dot11.seq_ctrl = (seq & 0x0FFF) << 4;

    LinkControlHeader lhdr{static_cast<uint8_t>(type), channel, metric};

    std::memcpy(buf, &rtap, sizeof(RadiotapHeader));
    std::memcpy(buf + sizeof(RadiotapHeader), &dot11, sizeof(Ieee80211Header));
    std::memcpy(buf + sizeof(RadiotapHeader) + sizeof(Ieee80211Header), &lhdr, sizeof(LinkControlHeader));
}
// ============================================================================
// MODE MASTER : Émission vidéo + Auto-MCS 20 MHz + Micro-scan adaptatif
// ============================================================================
int run_master_tx(std::unique_ptr<IRadio>& dev, IRtlRadio* rtl, uint8_t initial_ch) {
    std::atomic<uint8_t> active_channel{initial_ch};
    std::atomic<uint8_t> current_mcs{3};
    std::atomic<int> peer_rssi{0};
    std::atomic<int64_t> last_feedback_ms{0};
    std::atomic<uint16_t> global_seq{0};
    std::mutex radio_mtx;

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
            if (len < FULL_RX_HDR_SIZE) return;

            const auto* dot11 = reinterpret_cast<const Ieee80211Header*>(pkt.Data.data());
            if (std::memcmp(dot11->addr2, LINK_MAC.data(), 6) != 0) return;

            const auto* lhdr = reinterpret_cast<const LinkControlHeader*>(pkt.Data.data() + sizeof(Ieee80211Header));
            if (lhdr->msg_type == static_cast<uint8_t>(LinkMsgType::RX_FEEDBACK)) {
                peer_rssi.store(lhdr->metric, std::memory_order_relaxed);
                last_feedback_ms.store(now_ms(), std::memory_order_relaxed);
            }
        });
    });

    int udp_fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    if (udp_fd < 0) {
        std::cerr << "[MASTER] Erreur création socket UDP\n";
        return 1;
    }

    int rcvbuf = 2 * 1024 * 1024;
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

    std::atomic<uint64_t> tx_packets{0};
    std::atomic<uint64_t> tx_bytes{0};

    std::thread tx_thread([&]() {
        std::array<uint8_t, MAX_FRAME_SIZE> frame_buf{};
        std::deque<DelayedPacket> retry_queue;

        RadiotapHeader rtap{};
        Ieee80211Header dot11{};
        LinkControlHeader link_hdr{};
        std::memcpy(dot11.addr2, LINK_MAC.data(), 6);
        std::memcpy(dot11.addr3, LINK_MAC.data(), 6);
        std::memcpy(frame_buf.data(), &rtap, sizeof(RadiotapHeader));

        auto last_heartbeat = std::chrono::steady_clock::now();
        pollfd pfd{udp_fd, POLLIN, 0};

        while (g_running.load(std::memory_order_relaxed)) {
            if (g_scanning.load(std::memory_order_relaxed)) {
                std::this_thread::sleep_for(300us);
                continue;
            }

            // Envoi des copies de redondance (+12 ms) conservées même après un saut de canal
            auto now = std::chrono::steady_clock::now();
            while (!retry_queue.empty() && retry_queue.front().send_at <= now) {
                if (g_scanning.load(std::memory_order_relaxed)) break;
                auto& item = retry_queue.front();
                item.data[sizeof(RadiotapHeader) + sizeof(Ieee80211Header) + 1] =
                    active_channel.load(std::memory_order_relaxed);
                {
                    std::lock_guard<std::mutex> lk(radio_mtx);
                    if (dev->send_packet(item.data.data(), item.len)) {
                        tx_packets.fetch_add(1, std::memory_order_relaxed);
                    }
                }
                retry_queue.pop_front();
            }

            int timeout_ms = 5;
            if (!retry_queue.empty()) {
                auto diff = std::chrono::duration_cast<std::chrono::milliseconds>(retry_queue.front().send_at - now).count();
                timeout_ms = std::clamp(static_cast<int>(diff), 0, 5);
            }

            int ret = poll(&pfd, 1, timeout_ms);
            bool received_any = false;

            if (ret > 0 && (pfd.revents & POLLIN)) {
                while (g_running.load(std::memory_order_relaxed) && !g_scanning.load(std::memory_order_relaxed)) {
                    ssize_t n = recv(udp_fd, frame_buf.data() + FULL_TX_HDR_SIZE, MAX_FRAME_SIZE - FULL_TX_HDR_SIZE, 0);
                    if (n <= 0) break;

                    received_any = true;
                    const size_t total_len = FULL_TX_HDR_SIZE + static_cast<size_t>(n);
                    uint16_t seq = global_seq.fetch_add(1, std::memory_order_relaxed);

                    dot11.seq_ctrl = (seq & 0x0FFF) << 4;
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
                        dp.send_at = std::chrono::steady_clock::now() + 12ms;
                        dp.len = total_len;
                        std::memcpy(dp.data.data(), frame_buf.data(), total_len);
                        retry_queue.push_back(std::move(dp));
                    }
                }
            }

            if (received_any) {
                last_heartbeat = std::chrono::steady_clock::now();
            } else if (!g_scanning.load(std::memory_order_relaxed)) {
                auto now_hb = std::chrono::steady_clock::now();
                if (now_hb - last_heartbeat >= 100ms) {
                    last_heartbeat = now_hb;
                    uint16_t seq = global_seq.fetch_add(1, std::memory_order_relaxed);
                    build_control_frame(frame_buf.data(), seq, LinkMsgType::CHAN_SWITCH,
                                        active_channel.load(std::memory_order_relaxed),
                                        current_mcs.load(std::memory_order_relaxed));

                    std::lock_guard<std::mutex> lk(radio_mtx);
                    dev->send_packet(frame_buf.data(), FULL_TX_HDR_SIZE);
                }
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
              << " (20 MHz | Auto-MCS | Scan Adaptatif Non-Bloquant)...\n";

    size_t probe_idx = 0;
    uint64_t step = 0;
    int cooldown_steps = 8;
    int mcs_up_streak = 0;
    int fb_loss_streak = 0;
    int cur_ch_idx = 0;
    for (size_t i = 0; i < NUM_5G_CHANNELS; ++i) {
        if (CHANNELS_5G[i] == initial_ch) cur_ch_idx = static_cast<int>(i);
    }
    auto last_log_time = std::chrono::steady_clock::now();

    while (g_running.load(std::memory_order_relaxed)) {
        uint8_t cur_ch = active_channel.load(std::memory_order_relaxed);
        for (size_t i = 0; i < NUM_5G_CHANNELS; ++i) {
            if (CHANNELS_5G[i] == cur_ch) { cur_ch_idx = static_cast<int>(i); break; }
        }

        // Cadence adaptative : calme (180 ms) si canal propre, rapide (60 ms) dès qu'un bruit apparaît
        bool alert_mode = (ema_scores[cur_ch_idx] > 40.0f);
        std::this_thread::sleep_for(alert_mode ? 60ms : 180ms);
        if (!g_running.load(std::memory_order_relaxed)) break;

        // 1. Gestion Auto-MCS avec hystérésis et tolérance de 2000 ms
        int fb_age = static_cast<int>(now_ms() - last_feedback_ms.load(std::memory_order_relaxed));
        bool fb_valid = (last_feedback_ms.load(std::memory_order_relaxed) > 0 && fb_age < 2000);
        int rssi_val = fb_valid ? peer_rssi.load(std::memory_order_relaxed) : 0;

        if (!fb_valid && last_feedback_ms.load(std::memory_order_relaxed) > 0) {
            fb_loss_streak++;
        } else {
            fb_loss_streak = 0;
        }

        uint8_t cur_mcs = current_mcs.load(std::memory_order_relaxed);
        uint8_t desired_mcs = compute_target_mcs_hysteresis(rssi_val, cur_mcs);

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

        // 2. Lecture instantanée non-bloquante du canal actif + sonde courte (1 ms) du canal candidat
        int probe_ch = CHANNELS_5G[probe_idx];
        decltype(rtl->GetRxEnergy(true)) e_cur{}, e_probe{};

        {
            std::lock_guard<std::mutex> lk(radio_mtx);
            e_cur = rtl->GetRxEnergy(true); // Lecture directe sans couper l'émission vidéo
        }

        if (probe_ch != cur_ch) {
            g_scanning.store(true, std::memory_order_relaxed);
            {
                std::lock_guard<std::mutex> lk(radio_mtx);
                rtl->FastRetune(static_cast<uint8_t>(probe_ch), true);
                precise_wait_us(PLL_SETTLE_US);
                (void)rtl->GetRxEnergy(true);
                precise_wait_us(DWELL_TIME_US);
                e_probe = rtl->GetRxEnergy(true);
                rtl->FastRetune(cur_ch, true);
                precise_wait_us(PLL_RETURN_SETTLE_US);
            }
            g_scanning.store(false, std::memory_order_relaxed);
        } else {
            e_probe = e_cur;
        }

        float raw_cur = ((e_cur.cca_ofdm + e_cur.cca_cck) * 2.5f) + ((e_cur.fa_ofdm + e_cur.fa_cck) * 1.5f);
        float score_cur = std::min(raw_cur, 500.0f);
        state[cur_ch_idx].score = score_cur;
        ema_scores[cur_ch_idx] = (step == 0) ? score_cur : (0.35f * ema_scores[cur_ch_idx] + 0.65f * score_cur);

        if (probe_ch != cur_ch) {
            float raw_p = (((e_probe.cca_ofdm + e_probe.cca_cck) * 2.5f) + ((e_probe.fa_ofdm + e_probe.fa_cck) * 1.5f)) * 1.5f;
            float score_p = std::min(raw_p, 500.0f);
            state[probe_idx].score = score_p;
            ema_scores[probe_idx] = (step < NUM_5G_CHANNELS) ? score_p : (0.50f * ema_scores[probe_idx] + 0.50f * score_p);
        }

        probe_idx = (probe_idx + 1) % NUM_5G_CHANNELS;
        step++;
        // 3. Évaluation continue à chaque pas
        std::array<ScanResult, NUM_5G_CHANNELS> results = state;
        float current_ch_cost = 999999.0f;

        for (size_t i = 0; i < NUM_5G_CHANNELS; ++i) {
            float self_e = 0.7f * results[i].score + 0.3f * ema_scores[i];
            float pen = 0.0f;
            for (size_t j = 0; j < NUM_5G_CHANNELS; ++j) {
                pen += std::min(state[j].score, ema_scores[j]) * penalty_matrix[i][j];
            }
            results[i].total_cost = self_e + pen;
            if (results[i].channel == cur_ch) current_ch_cost = results[i].total_cost;
        }

        std::sort(results.begin(), results.end(),
            [](const auto& a, const auto& b) { return a.total_cost < b.total_cost; });

        auto now = std::chrono::steady_clock::now();
        if (now - last_log_time >= 2s) {
            last_log_time = now;
            uint64_t pkts = tx_packets.exchange(0);
            uint64_t kbps = (tx_bytes.exchange(0) * 8) / 2000;

            std::cout << "[MASTER CH" << static_cast<int>(cur_ch)
                      << "(c=" << static_cast<int>(std::round(current_ch_cost)) << ")"
                      << " | MCS" << static_cast<int>(current_mcs.load())
                      << " | RSSI_RX:" << rssi_val
                      << " | " << (pkts / 2) << " pkt/s | " << kbps << " kbps] Top 3 : ";
            for (size_t i = 0; i < 3; ++i) {
                std::cout << "CH" << results[i].channel
                          << "(c=" << static_cast<int>(std::round(results[i].total_cost)) << ") ";
            }
            std::cout << "\n";
        }

        // Sélection du meilleur canal bien éloigné (>= 100 MHz d'écart, ou >= 40 MHz en dernier recours)
        const ScanResult* best_candidate = nullptr;
        for (const auto& cand : results) {
            if (std::abs(channel_to_freq_mhz(cand.channel) - channel_to_freq_mhz(cur_ch)) >= 100) {
                best_candidate = &cand;
                break;
            }
        }
        if (best_candidate == nullptr) {
            for (const auto& cand : results) {
                if (std::abs(channel_to_freq_mhz(cand.channel) - channel_to_freq_mhz(cur_ch)) >= 40) {
                    best_candidate = &cand;
                    break;
                }
            }
        }

        // Réaction immédiate sur brouillage net (c > 85) avec un gain >= 20 pts
        bool channel_noisy = (best_candidate != nullptr) && (
            (current_ch_cost > 85.0f &&
             best_candidate->total_cost < current_ch_cost * 0.70f &&
             (current_ch_cost - best_candidate->total_cost) >= 20.0f)
        );

        bool link_trouble = ((fb_loss_streak >= 10 || (rssi_val > 0 && rssi_val < 62)) &&
                             best_candidate != nullptr &&
                             (current_ch_cost - best_candidate->total_cost) >= 15.0f);

        if (cooldown_steps > 0) {
            cooldown_steps--;
        } else if (step >= NUM_5G_CHANNELS && (channel_noisy || link_trouble)) {
            uint8_t next_ch = static_cast<uint8_t>(best_candidate->channel);
            std::cout << ">>> [MASTER] BASCULEMENT RAPIDE ("
                      << (link_trouble ? "Perte/RSSI" : "Bruit Spectre") << ") : CH"
                      << static_cast<int>(cur_ch) << "(c=" << static_cast<int>(std::round(current_ch_cost))
                      << ") -> CH" << static_cast<int>(next_ch)
                      << "(c=" << static_cast<int>(std::round(best_candidate->total_cost)) << ") <<<\n";

            std::array<uint8_t, FULL_TX_HDR_SIZE> ctrl_pkt{};
            g_scanning.store(true, std::memory_order_relaxed);
            {
                std::lock_guard<std::mutex> lk(radio_mtx);
                for (int b = 0; b < 10; ++b) {
                    uint16_t seq = global_seq.fetch_add(1, std::memory_order_relaxed);
                    build_control_frame(ctrl_pkt.data(), seq, LinkMsgType::CHAN_SWITCH,
                                        next_ch, current_mcs.load());
                    dev->send_packet(ctrl_pkt.data(), ctrl_pkt.size());
                    precise_wait_us(500);
                }
                dev->SetMonitorChannel(SelectedChannel{
                    .Channel = next_ch,
                    .ChannelOffset = 0,
                    .ChannelWidth = CHANNEL_WIDTH_20
                });
                active_channel.store(next_ch, std::memory_order_relaxed);

                precise_wait_us(500);
                for (int b = 0; b < 5; ++b) {
                    uint16_t seq = global_seq.fetch_add(1, std::memory_order_relaxed);
                    build_control_frame(ctrl_pkt.data(), seq, LinkMsgType::CHAN_SWITCH,
                                        next_ch, current_mcs.load());
                    dev->send_packet(ctrl_pkt.data(), ctrl_pkt.size());
                    precise_wait_us(400);
                }
            }
            g_scanning.store(false, std::memory_order_relaxed);
            fb_loss_streak = 0;
            cooldown_steps = 25;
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
    if (udp_fd < 0) {
        std::cerr << "[RECEIVER] Erreur création socket UDP\n";
        return 1;
    }

    int sndbuf = 2 * 1024 * 1024;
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
    std::atomic<int64_t> last_valid_rx_ms{now_ms()};
    std::mutex radio_mtx;

    std::array<int64_t, 4096> seq_timestamp_ms{};
    seq_timestamp_ms.fill(-10000);

    auto packet_callback = [&](const Packet& pkt) {
        if (pkt.RxAtrib.pkt_rpt_type != RX_PACKET_TYPE::NORMAL_RX) return;
        if (pkt.RxAtrib.crc_err) return;

        size_t total_len = pkt.Data.size();
        if (pkt.RxAtrib.fcs_present && total_len >= 4) total_len -= 4;
        if (total_len < FULL_RX_HDR_SIZE) return;

        const uint8_t* raw = pkt.Data.data();
        const auto* dot11 = reinterpret_cast<const Ieee80211Header*>(raw);
        if (std::memcmp(dot11->addr2, LINK_MAC.data(), 6) != 0) return;

        const auto* lhdr = reinterpret_cast<const LinkControlHeader*>(raw + sizeof(Ieee80211Header));
        if (lhdr->msg_type != static_cast<uint8_t>(LinkMsgType::VIDEO_DATA) &&
            lhdr->msg_type != static_cast<uint8_t>(LinkMsgType::CHAN_SWITCH)) {
            return;
        }

        int64_t t_now = now_ms();
        last_valid_rx_ms.store(t_now, std::memory_order_relaxed);

        if (pkt.RxAtrib.physt) {
            int rssi = std::max(pkt.RxAtrib.rssi[0], pkt.RxAtrib.rssi[1]);
            if (rssi > 0) last_rssi.store(rssi, std::memory_order_relaxed);
        }
        if (lhdr->metric <= 7) {
            master_mcs.store(lhdr->metric, std::memory_order_relaxed);
        }

        uint8_t cur = current_rx_ch.load(std::memory_order_relaxed);
        if (is_valid_5g_channel(lhdr->target_channel) && lhdr->target_channel != cur) {
            requested_rx_ch.store(lhdr->target_channel, std::memory_order_relaxed);
        }
        if (lhdr->msg_type == static_cast<uint8_t>(LinkMsgType::CHAN_SWITCH)) {
            return;
        }

        uint16_t seq = (dot11->seq_ctrl >> 4) & 0x0FFF;
        if (t_now - seq_timestamp_ms[seq] < 100) {
            rx_dup_pkts.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        seq_timestamp_ms[seq] = t_now;

        if (total_len > FULL_RX_HDR_SIZE) {
            const uint8_t* payload = raw + FULL_RX_HDR_SIZE;
            size_t payload_len = total_len - FULL_RX_HDR_SIZE;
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
    {
        std::lock_guard<std::mutex> lk(radio_mtx);
        dev->SetCcaMode(true);
        apply_ht_mcs_20mhz(dev, 1);
    }
    std::array<uint8_t, FULL_TX_HDR_SIZE> fb_pkt{};
    uint16_t fb_seq = 0;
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
            {
                std::lock_guard<std::mutex> lk(radio_mtx);
                dev->SetMonitorChannel(SelectedChannel{
                    .Channel = req,
                    .ChannelOffset = 0,
                    .ChannelWidth = CHANNEL_WIDTH_20
                });
            }
            current_rx_ch.store(req, std::memory_order_relaxed);
            last_valid_rx_ms.store(now_ms(), std::memory_order_relaxed);
        } else if (silence_ms > 1500) {
            uint8_t seek_ch = static_cast<uint8_t>(CHANNELS_5G[scan_idx]);
            scan_idx = (scan_idx + 1) % NUM_5G_CHANNELS;
            {
                std::lock_guard<std::mutex> lk(radio_mtx);
                dev->SetMonitorChannel(SelectedChannel{
                    .Channel = seek_ch,
                    .ChannelOffset = 0,
                    .ChannelWidth = CHANNEL_WIDTH_20
                });
            }
            current_rx_ch.store(seek_ch, std::memory_order_relaxed);
            requested_rx_ch.store(seek_ch, std::memory_order_relaxed);
            std::this_thread::sleep_for(120ms);
        }

        auto now = std::chrono::steady_clock::now();
        if (silence_ms < 500 && (now - last_fb_send >= 100ms)) {
            last_fb_send = now;
            uint8_t rssi_byte = static_cast<uint8_t>(std::clamp(last_rssi.load(std::memory_order_relaxed), 0, 255));
            build_control_frame(fb_pkt.data(), fb_seq++, LinkMsgType::RX_FEEDBACK, cur, rssi_byte);

            std::lock_guard<std::mutex> lk(radio_mtx);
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

    if (!is_valid_5g_channel(channel)) {
        std::cerr << "Canal 5 GHz invalide (" << static_cast<int>(channel) << "). Utilisation de CH140 par defaut.\n";
        channel = 140;
    }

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

