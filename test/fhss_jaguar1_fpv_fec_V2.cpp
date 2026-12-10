/*
g++ -std=c++20 -O3 fhss_jaguar1_fpv_fec_V2.cpp -I../devourer/src -I ../devourer/examples/common ../devourer/build/libdevourer.a $(pkg-config --cflags --libs libusb-1.0) -lpthread -o fhss_jaguar1_fpv_fec_V2

Usage TX : sudo ./fhss_jaguar1_fpv_fec_V2 tx [port_udp] [fichier_trace.jsonl] [power_index_0_63]
Usage RX : sudo ./fhss_jaguar1_fpv_fec_V2 rx [port_udp] [fichier_trace.jsonl] [pre_lead_us] [band_timeout_ms]

gst-launch-1.0 -v \
  videotestsrc is-live=true pattern=bar ! \
  video/x-raw,format=I420,width=960,height=540,framerate=30/1 ! \
  timeoverlay time-mode=buffer-count shaded-background=true font-desc="Sans 28" ! \
  x265enc tune=zerolatency speed-preset=ultrafast bitrate=1800 key-int-max=15 \
    option-string="open-gop=0:scenecut=0:bframes=0:repeat-headers=1:slices=1:vbv-maxrate=1800:vbv-bufsize=270" ! \
  rtph265pay config-interval=1 mtu=1000 ! \
  udpsink host=127.0.0.1 port=5000 sync=false async=false


./fhss_jaguar1_fpv_fec_V2 tx 5000 trace_tx.jsonl 44


gst-launch-1.0 -v \
  udpsrc port=5001 caps="application/x-rtp,media=video,clock-rate=90000,encoding-name=H265,payload=96" ! \
  rtpjitterbuffer latency=35 do-lost=true ! \
  rtph265depay ! \
  h265parse ! \
  avdec_h265 max-threads=4 ! \
  fpsdisplaysink video-sink="xvimagesink sync=false" text-overlay=false sync=false


./fhss_jaguar1_fpv_fec_V2 rx 5001 trace_rx.jsonl 4500 180

*/
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#include <libusb-1.0/libusb.h>

#include "DeviceConfig.h"
#include "DeviceSession.h"
#include "IRadio.h"
#include "RxPacket.h"
#include "SignalStop.h"
#include "UsbOpen.h"
#include "WiFiDriver.h"
#include "logger.h"

constexpr size_t BAND_24G_COUNT = 13;
constexpr size_t BAND_5G_COUNT  = 25;
constexpr size_t TOTAL_CHANNELS = BAND_24G_COUNT + BAND_5G_COUNT;
constexpr size_t MAX_RTP_MTU    = 1460;

struct ChannelEntry {
    uint8_t  ieee_chan;
    uint16_t freq_mhz;
    uint8_t  band_id; // 0 = 2.4 GHz, 1 = 5 GHz
};

static constexpr ChannelEntry CHANNEL_TABLE[TOTAL_CHANNELS] = {
    // Bande 0 : 2,4 GHz (13 canaux - 20 MHz)
    {1, 2412, 0}, {2, 2417, 0}, {3, 2422, 0}, {4, 2427, 0}, {5, 2432, 0},
    {6, 2437, 0}, {7, 2442, 0}, {8, 2447, 0}, {9, 2452, 0}, {10, 2457, 0},
    {11, 2462, 0}, {12, 2467, 0}, {13, 2472, 0},

    // Bande 1 : 5 GHz (25 canaux - 20 MHz)
    {36, 5180, 1}, {40, 5200, 1}, {44, 5220, 1}, {48, 5240, 1},
    {52, 5260, 1}, {56, 5280, 1}, {60, 5300, 1}, {64, 5320, 1},
    {100, 5500, 1}, {104, 5520, 1}, {108, 5540, 1}, {112, 5560, 1},
    {116, 5580, 1}, {120, 5600, 1}, {124, 5620, 1}, {128, 5640, 1},
    {132, 5660, 1}, {136, 5680, 1}, {140, 5700, 1}, {144, 5720, 1},
    {149, 5745, 1}, {153, 5765, 1}, {157, 5785, 1}, {161, 5805, 1},
    {165, 5825, 1}
};
class JsonTraceLogger {
public:
    explicit JsonTraceLogger(const char *filepath) {
        _fp = std::fopen(filepath, "w");
        if (!_fp) {
            std::fprintf(stderr, "[ERR] Impossible d'ouvrir le fichier JSON %s\n", filepath);
        }
    }

    ~JsonTraceLogger() {
        if (_fp) {
            std::fflush(_fp);
            std::fclose(_fp);
        }
    }

    uint64_t NowUs() const {
        auto now = std::chrono::steady_clock::now().time_since_epoch();
        return static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(now).count());
    }

    template <typename... Args>
    void WriteEvent(const char *fmt, Args... args) {
        if (!_fp) return;
        std::lock_guard<std::mutex> lk(_mu);
        std::fprintf(_fp, fmt, args...);
        std::fflush(_fp);
    }

private:
    std::FILE *_fp = nullptr;
    std::mutex _mu;
};

static inline uint64_t rotl64(uint64_t x, int b) {
    return (x << b) | (x >> (64 - b));
}

#define SIPROUND do { \
    v0 += v1; v1 = rotl64(v1, 13); v1 ^= v0; v0 = rotl64(v0, 32); \
    v2 += v3; v3 = rotl64(v3, 16); v3 ^= v2; \
    v0 += v3; v3 = rotl64(v3, 21); v3 ^= v0; \
    v2 += v1; v1 = rotl64(v1, 17); v1 ^= v2; v2 = rotl64(v2, 32); \
} while (0)

static uint64_t siphash24(uint64_t k0, uint64_t k1, uint64_t cycle_id, uint64_t band_id, uint64_t step) {
    uint64_t v0 = 0x736f6d6570736575ULL ^ k0;
    uint64_t v1 = 0x646f72616e646f6dULL ^ k1;
    uint64_t v2 = 0x6c7967656e657261ULL ^ k0;
    uint64_t v3 = 0x7465646279746573ULL ^ k1;

    uint64_t m0 = cycle_id;
    uint64_t m1 = (band_id << 32) | (step & 0xFFFFFFFFULL);
    uint64_t b  = static_cast<uint64_t>(16) << 56;

    v3 ^= m0; SIPROUND; SIPROUND; v0 ^= m0;
    v3 ^= m1; SIPROUND; SIPROUND; v0 ^= m1;
    v3 ^= b;  SIPROUND; SIPROUND; v0 ^= b;

    v2 ^= 0xff;
    SIPROUND; SIPROUND; SIPROUND; SIPROUND;
    return (v0 ^ v1) ^ (v2 ^ v3);
}

class FhssSequenceEngine {
public:
    FhssSequenceEngine(uint64_t k0, uint64_t k1) : _k0(k0), _k1(k1) {}

    void BuildCycleSequence(uint64_t cycle_id, uint8_t out_seq[TOTAL_CHANNELS]) const {
        uint8_t idx_24g[BAND_24G_COUNT];
        uint8_t idx_5g[BAND_5G_COUNT];

        for (uint8_t i = 0; i < BAND_24G_COUNT; ++i) idx_24g[i] = i;
        for (uint8_t i = 0; i < BAND_5G_COUNT; ++i)  idx_5g[i]  = static_cast<uint8_t>(BAND_24G_COUNT + i);

        for (int i = static_cast<int>(BAND_24G_COUNT) - 1; i > 0; --i) {
            uint64_t rnd = siphash24(_k0, _k1, cycle_id, 0, static_cast<uint64_t>(i));
            int j = static_cast<int>(rnd % static_cast<uint64_t>(i + 1));
            std::swap(idx_24g[i], idx_24g[j]);
        }

        for (int i = static_cast<int>(BAND_5G_COUNT) - 1; i > 0; --i) {
            uint64_t rnd = siphash24(_k0, _k1, cycle_id, 1, static_cast<uint64_t>(i));
            int j = static_cast<int>(rnd % static_cast<uint64_t>(i + 1));
            std::swap(idx_5g[i], idx_5g[j]);
        }

        std::memcpy(&out_seq[0], idx_24g, BAND_24G_COUNT);
        std::memcpy(&out_seq[BAND_24G_COUNT], idx_5g, BAND_5G_COUNT);
    }

private:
    uint64_t _k0;
    uint64_t _k1;
};
#pragma pack(push, 1)
struct RadiotapHtStbcSgi {
    uint8_t  it_version = 0;
    uint8_t  it_pad     = 0;
    uint16_t it_len     = sizeof(RadiotapHtStbcSgi);
    uint32_t it_present = (1U << 19); // IEEE80211_RADIOTAP_MCS
    uint8_t  mcs_known  = 0x01 | 0x02 | 0x04 | 0x20; // BW | MCS | GI | STBC
    uint8_t  mcs_flags  = 0x04 | 0x20;              // 20 MHz | Short GI | STBC 1-stream
    uint8_t  mcs_index  = 1;                        // MCS 1 pour Heartbeat, MCS 3 pour Vidéo
};

struct HeartbeatPayload {
    uint32_t magic     = 0x4A473148; // "JG1H"
    uint64_t cycle_id  = 0;
    uint8_t  slot_idx  = 0;
    uint8_t  band_id   = 0;
    uint8_t  ieee_chan = 0;
};

struct HeartbeatFrame {
    RadiotapHtStbcSgi rtap;
    uint8_t  fc[2]    = {0x08, 0x00};
    uint16_t duration = 0;
    uint8_t  addr1[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    uint8_t  addr2[6] = {0x02, 0x4A, 0x47, 0x01, 0x00, 0x01};
    uint8_t  addr3[6] = {0x02, 0x4A, 0x47, 0x01, 0x00, 0x01};
    uint16_t seq_ctrl = 0;
    HeartbeatPayload body;
};

struct VideoChunkHeader {
    uint32_t magic       = 0x4A473156; // "JG1V"
    uint32_t video_seq   = 0;
    uint16_t payload_len = 0;
};

struct VideoAirFrame {
    RadiotapHtStbcSgi rtap;
    uint8_t  fc[2]    = {0x08, 0x00};
    uint16_t duration = 0;
    uint8_t  addr1[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    uint8_t  addr2[6] = {0x02, 0x4A, 0x47, 0x01, 0x00, 0x01};
    uint8_t  addr3[6] = {0x02, 0x4A, 0x47, 0x01, 0x00, 0x01};
    uint16_t seq_ctrl = 0;
    VideoChunkHeader hdr;
    uint8_t  rtp_data[MAX_RTP_MTU];
};
#pragma pack(pop)

struct FecBackupPacket {
    uint32_t video_seq;
    std::vector<uint8_t> rtp_payload;
};

static bool IsH265KeyOrHeaderPacket(const uint8_t *rtp_pkt, size_t len) {
    if (len < 14) return false;
    size_t offset = 12 + (rtp_pkt[0] & 0x0F) * 4;
    if (rtp_pkt[0] & 0x10) {
        if (len < offset + 4) return false;
        uint16_t ext_len = (static_cast<uint16_t>(rtp_pkt[offset + 2]) << 8) | rtp_pkt[offset + 3];
        offset += 4 + ext_len * 4;
    }
    if (len < offset + 2) return false;

    uint8_t nal_type = (rtp_pkt[offset] >> 1) & 0x3F;
    if (nal_type == 49) {
        if (len < offset + 3) return false;
        nal_type = rtp_pkt[offset + 2] & 0x3F;
    }

    return (nal_type >= 16 && nal_type <= 21) ||
           nal_type == 32 || nal_type == 33 || nal_type == 34 || nal_type == 48;
}
class Jaguar1FhssFpvTransceiver {
public:
    Jaguar1FhssFpvTransceiver(IRadio &radio, JsonTraceLogger &logger, uint64_t k0, uint64_t k1)
        : _radio(radio), _log(logger), _engine(k0, k1) {
        _seen_seq_ring.fill(0);
    }

    ~Jaguar1FhssFpvTransceiver() {
        if (_udp_sock >= 0) ::close(_udp_sock);
    }

    bool VerifyHardwareCaps(const char *role) {
        auto caps = _radio.GetAdapterCaps();
        auto tx_caps = _radio.GetTxCaps();
        auto rx_paths = _radio.GetActiveRxPaths();

        _log.WriteEvent(
            "{\"ts_us\":%llu,\"role\":\"%s\",\"event\":\"caps\",\"chip\":\"%s\","
            "\"fast_retune\":%s,\"stbc\":%s,\"sgi\":%s,\"tx_chains\":%u,\"rx_chains\":%u,\"rx_mask\":%u}\n",
            static_cast<unsigned long long>(_log.NowUs()),
            role,
            caps.chip_name ? caps.chip_name : "unknown",
            caps.fastretune_ok ? "true" : "false",
            tx_caps.stbc_ok ? "true" : "false",
            tx_caps.sgi_ok ? "true" : "false",
            caps.tx_chains,
            caps.rx_chains,
            rx_paths.active_mask);

        return tx_caps.stbc_ok && tx_caps.sgi_ok;
    }

    bool InitUdpBridge(bool is_tx, uint16_t udp_port) {
        _udp_sock = ::socket(AF_INET, SOCK_DGRAM, 0);
        if (_udp_sock < 0) return false;

        int rcvbuf = 512 * 1024;
        ::setsockopt(_udp_sock, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));

        if (is_tx) {
            sockaddr_in addr{};
            addr.sin_family      = AF_INET;
            addr.sin_addr.s_addr = htonl(INADDR_ANY);
            addr.sin_port        = htons(udp_port);
            if (::bind(_udp_sock, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) < 0) {
                std::fprintf(stderr, "[ERR] Impossible de lier le port UDP %u\n", udp_port);
                return false;
            }
        } else {
            _rx_dst_addr.sin_family      = AF_INET;
            _rx_dst_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            _rx_dst_addr.sin_port        = htons(udp_port);
        }
        return true;
    }
    void RunTx(std::chrono::microseconds slot_duration, uint16_t udp_in_port) {
        if (!InitUdpBridge(true, udp_in_port)) return;

        constexpr size_t MAX_TX_QUEUE_PKTS = 240;

        std::thread udp_reader([this, MAX_TX_QUEUE_PKTS]() {
            std::vector<uint8_t> buf(MAX_RTP_MTU);
            while (!_stop.load(std::memory_order_acquire)) {
                struct timeval tv{0, 50000};
                fd_set rfds;
                FD_ZERO(&rfds);
                FD_SET(_udp_sock, &rfds);
                if (::select(_udp_sock + 1, &rfds, nullptr, nullptr, &tv) <= 0) continue;

                ssize_t n = ::recv(_udp_sock, buf.data(), buf.size(), 0);
                if (n > 0) {
                    _udp_in_pkts.fetch_add(1, std::memory_order_relaxed);
                    std::lock_guard<std::mutex> lk(_tx_q_mu);

                    if (_tx_queue.size() >= MAX_TX_QUEUE_PKTS) {
                        auto victim = _tx_queue.end();
                        for (auto it = _tx_queue.begin(); it != _tx_queue.end(); ++it) {
                            if (!IsH265KeyOrHeaderPacket(it->data(), it->size())) {
                                victim = it;
                                break;
                            }
                        }

                        if (victim != _tx_queue.end()) {
                            _tx_queue.erase(victim);
                            _udp_drop_p_pkts.fetch_add(1, std::memory_order_relaxed);
                        } else {
                            _tx_queue.pop_front();
                            _udp_drop_key_pkts.fetch_add(1, std::memory_order_relaxed);
                        }
                    }

                    _tx_queue.emplace_back(buf.begin(), buf.begin() + n);
                }
            }
        });

        uint64_t cycle_id = 1;
        uint32_t video_seq = 0;
        uint8_t  seq[TOTAL_CHANNELS];
        VideoAirFrame vframe{};
        vframe.rtap.mcs_index = 3; // MCS 3 (16-QAM 1/2, STBC + SGI)

        std::deque<FecBackupPacket> fec_prev_slot_pkts;
        uint64_t rate_win_start_us = _log.NowUs();
        uint64_t rate_win_bytes = 0;
        double   last_tx_rate_kbps = 0.0;

        while (!_stop.load(std::memory_order_acquire)) {
            _engine.BuildCycleSequence(cycle_id, seq);
            auto band_epoch = std::chrono::steady_clock::now();
            uint64_t band_slot_offset = 0;

            for (uint8_t slot = 0; slot < TOTAL_CHANNELS && !_stop.load(std::memory_order_acquire); ++slot) {
                const auto &ch = CHANNEL_TABLE[seq[slot]];
                const bool is_slow_slot =
                    (slot == 0 || slot == 1 || slot == BAND_24G_COUNT || slot == (BAND_24G_COUNT + 1));

                auto t0 = std::chrono::steady_clock::now();
                _radio.FastRetune(ch.ieee_chan, true);
                auto retune_us = std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - t0).count();

                if (is_slow_slot) {
                    band_epoch = std::chrono::steady_clock::now();
                    band_slot_offset = 0;
                }

                HeartbeatFrame hb;
                hb.body.cycle_id  = cycle_id;
                hb.body.slot_idx  = slot;
                hb.body.band_id   = ch.band_id;
                hb.body.ieee_chan = ch.ieee_chan;
                bool ok = _radio.send_packet(reinterpret_cast<const uint8_t *>(&hb), sizeof(hb));

                uint32_t vid_pkts_sent = 0;
                uint32_t fec_pkts_sent = 0;
                uint32_t vid_bytes_sent = 0;
                std::deque<FecBackupPacket> fec_cur_slot_pkts;

                if (!is_slow_slot) {
                    const auto slot_deadline = band_epoch + slot_duration * (band_slot_offset + 1);

                    // 1. Envoi des nouveaux paquets vidéo (max 14/slot pour éviter la saturation post-bascule)
                    while (vid_pkts_sent < 14 &&
                           std::chrono::steady_clock::now() + std::chrono::milliseconds(4) < slot_deadline) {
                        std::vector<uint8_t> rtp_pkt;
                        {
                            std::lock_guard<std::mutex> lk(_tx_q_mu);
                            if (_tx_queue.empty()) break;
                            rtp_pkt = std::move(_tx_queue.front());
                            _tx_queue.pop_front();
                        }

                        uint32_t cur_seq = ++video_seq;
                        vframe.hdr.video_seq   = cur_seq;
                        vframe.hdr.payload_len = static_cast<uint16_t>(rtp_pkt.size());
                        std::memcpy(vframe.rtp_data, rtp_pkt.data(), rtp_pkt.size());

                        const size_t total_air_len =
                            sizeof(VideoAirFrame) - MAX_RTP_MTU + rtp_pkt.size();
                        if (_radio.send_packet(reinterpret_cast<const uint8_t *>(&vframe), total_air_len)) {
                            ++vid_pkts_sent;
                            vid_bytes_sent += static_cast<uint32_t>(rtp_pkt.size());
                            fec_cur_slot_pkts.push_back({cur_seq, std::move(rtp_pkt)});
                        }
                    }

                    // 2. Redondance FEC : réémission des paquets du canal précédent sur ce nouveau canal
                    while (!fec_prev_slot_pkts.empty() &&
                           (vid_pkts_sent + fec_pkts_sent) < 18 &&
                           std::chrono::steady_clock::now() + std::chrono::milliseconds(4) < slot_deadline) {
                        FecBackupPacket backup = std::move(fec_prev_slot_pkts.front());
                        fec_prev_slot_pkts.pop_front();

                        vframe.hdr.video_seq   = backup.video_seq;
                        vframe.hdr.payload_len = static_cast<uint16_t>(backup.rtp_payload.size());
                        std::memcpy(vframe.rtp_data, backup.rtp_payload.data(), backup.rtp_payload.size());

                        const size_t total_air_len =
                            sizeof(VideoAirFrame) - MAX_RTP_MTU + backup.rtp_payload.size();
                        if (_radio.send_packet(reinterpret_cast<const uint8_t *>(&vframe), total_air_len)) {
                            ++fec_pkts_sent;
                        }
                    }

                    fec_prev_slot_pkts = std::move(fec_cur_slot_pkts);
                }

                const uint64_t now_us = _log.NowUs();
                rate_win_bytes += vid_bytes_sent;
                const uint64_t dt_us = now_us - rate_win_start_us;
                if (dt_us >= 500000) {
                    last_tx_rate_kbps = (static_cast<double>(rate_win_bytes) * 8000.0) / static_cast<double>(dt_us);
                    rate_win_bytes = 0;
                    rate_win_start_us = now_us;
                }

                const uint64_t in_pkts       = _udp_in_pkts.load(std::memory_order_relaxed);
                const uint64_t drop_p_pkts   = _udp_drop_p_pkts.load(std::memory_order_relaxed);
                const uint64_t drop_key_pkts = _udp_drop_key_pkts.load(std::memory_order_relaxed);
                const uint64_t total_drops   = drop_p_pkts + drop_key_pkts;

                const double udp_drop_pct = (in_pkts > 0)
                    ? (100.0 * static_cast<double>(total_drops) / static_cast<double>(in_pkts))
                    : 0.0;

                _log.WriteEvent(
                    "{\"ts_us\":%llu,\"role\":\"tx\",\"event\":\"hop_tx\",\"cycle\":%llu,"
                    "\"band\":\"%s\",\"slot\":%u,\"ch\":%u,\"freq_mhz\":%u,"
                    "\"retune_us\":%lld,\"hb_sent\":%s,\"vid_pkts\":%u,\"fec_pkts\":%u,\"vid_bytes\":%u,"
                    "\"tx_rate_kbps\":%.1f,\"udp_drop_pct\":%.2f,"
                    "\"drop_p_pkts\":%llu,\"drop_key_pkts\":%llu}\n",
                    static_cast<unsigned long long>(now_us),
                    static_cast<unsigned long long>(cycle_id),
                    (ch.band_id == 0) ? "2.4G" : "5.0G",
                    slot, ch.ieee_chan, ch.freq_mhz,
                    static_cast<long long>(retune_us),
                    ok ? "true" : "false",
                    vid_pkts_sent, fec_pkts_sent, vid_bytes_sent,
                    last_tx_rate_kbps, udp_drop_pct,
                    static_cast<unsigned long long>(drop_p_pkts),
                    static_cast<unsigned long long>(drop_key_pkts));

                ++band_slot_offset;
                std::this_thread::sleep_until(band_epoch + slot_duration * band_slot_offset);
            }
            ++cycle_id;
        }

        if (udp_reader.joinable()) udp_reader.join();
    }
    void RunRx(std::chrono::microseconds tx_slot_duration, uint16_t udp_out_port,
               int64_t pre_arrival_lead_us = 4500, int64_t band_trap_timeout_us = 180000) {
        if (!InitUdpBridge(false, udp_out_port)) return;

        const int64_t slot_us    = tx_slot_duration.count();
        const auto    hunt_dwell = tx_slot_duration / 2;

        _slot_duration_us.store(slot_us, std::memory_order_release);

        std::thread rx_worker([this]() {
            _radio.StartRxLoop([this](const Packet &pkt) {
                this->OnRxPacket(pkt);
            });
        });

        uint8_t  active_band    = 0;
        int      hunt_cursor    = static_cast<int>(BAND_24G_COUNT) - 1;
        uint8_t  sweeps_in_band = 0;
        uint64_t hunt_cycle     = 1;
        uint64_t last_tuned_abs = UINT64_MAX;
        uint8_t  seq[TOTAL_CHANNELS];

        while (!_stop.load(std::memory_order_acquire)) {
            if (_locked.load(std::memory_order_acquire)) {
                uint64_t anchor_abs  = _anchor_abs_slot.load(std::memory_order_acquire);
                int64_t  anchor_us   = _anchor_time_us.load(std::memory_order_acquire);
                const int64_t  last_hb_us  = _last_real_hb_us.load(std::memory_order_acquire);
                const int64_t  phase_trim  = _tsfl_phase_err_us.load(std::memory_order_acquire);
                const int64_t  now_us      = static_cast<int64_t>(_log.NowUs());

                const int64_t since_last_hb_us = (now_us > last_hb_us) ? (now_us - last_hb_us) : 0;
                if (since_last_hb_us > 45 * slot_us) {
                    _locked.store(false, std::memory_order_release);
                    _tsfl_ref_valid.store(false, std::memory_order_release);
                    _waiting_band_entry.store(false, std::memory_order_release);
                    last_tuned_abs = UINT64_MAX;
                    _log.WriteEvent(
                        "{\"ts_us\":%llu,\"role\":\"rx\",\"event\":\"sync_lost\",\"state\":\"hunt\"}\n",
                        static_cast<unsigned long long>(now_us));
                    continue;
                }

                if (_waiting_band_entry.load(std::memory_order_acquire)) {
                    const int64_t trap_elapsed = now_us - _band_trap_end_us.load(std::memory_order_acquire);
                    if (trap_elapsed < band_trap_timeout_us) {
                        std::this_thread::sleep_for(std::chrono::microseconds(500));
                        continue;
                    }
                    const uint64_t catch_abs  = last_tuned_abs + ((last_tuned_abs % TOTAL_CHANNELS) < BAND_24G_COUNT ? 8 : 10);
                    const uint64_t catch_cid  = (catch_abs / TOTAL_CHANNELS) + 1;
                    const uint8_t  catch_slot = static_cast<uint8_t>(catch_abs % TOTAL_CHANNELS);

                    _engine.BuildCycleSequence(catch_cid, seq);
                    const auto &ch_catch = CHANNEL_TABLE[seq[catch_slot]];

                    auto t0 = std::chrono::steady_clock::now();
                    _radio.FastRetune(ch_catch.ieee_chan, true);
                    auto retune_us = std::chrono::duration_cast<std::chrono::microseconds>(
                        std::chrono::steady_clock::now() - t0).count();

                    last_tuned_abs = catch_abs;
                    const int64_t catch_now_us = static_cast<int64_t>(_log.NowUs());
                    _band_trap_end_us.store(catch_now_us, std::memory_order_release);

                    _log.WriteEvent(
                        "{\"ts_us\":%llu,\"role\":\"rx\",\"event\":\"hop_band_trap\",\"cycle\":%llu,"
                        "\"band\":\"%s\",\"slot\":%u,\"ch\":%u,\"freq_mhz\":%u,\"retune_us\":%lld}\n",
                        static_cast<unsigned long long>(catch_now_us),
                        static_cast<unsigned long long>(catch_cid),
                        (ch_catch.band_id == 0) ? "2.4G" : "5.0G",
                        catch_slot, ch_catch.ieee_chan, ch_catch.freq_mhz,
                        static_cast<long long>(retune_us));
                    continue;
                }
                const int64_t  eff_anchor = anchor_us + _tsfl_phase_err_us.load(std::memory_order_acquire);
                const int64_t  elapsed_us = (now_us > eff_anchor) ? (now_us - eff_anchor) : 0;
                uint64_t target_abs_slot  = anchor_abs + static_cast<uint64_t>(elapsed_us / slot_us);

                if (target_abs_slot <= anchor_abs || (last_tuned_abs != UINT64_MAX && target_abs_slot <= last_tuned_abs)) {
                    target_abs_slot = (last_tuned_abs != UINT64_MAX && last_tuned_abs >= anchor_abs)
                                          ? (last_tuned_abs + 1)
                                          : (anchor_abs + 1);
                }

                const uint64_t c_id = (target_abs_slot / TOTAL_CHANNELS) + 1;
                const uint8_t  slot = static_cast<uint8_t>(target_abs_slot % TOTAL_CHANNELS);

                if (slot == 0 || slot == 1 || slot == BAND_24G_COUNT || slot == (BAND_24G_COUNT + 1)) {
                    _engine.BuildCycleSequence(c_id, seq);
                    const uint8_t base_slot  = (slot <= 1) ? 0 : static_cast<uint8_t>(BAND_24G_COUNT);
                    const uint8_t entry_slot = static_cast<uint8_t>(base_slot + 2);
                    const auto &ch_first = CHANNEL_TABLE[seq[base_slot]];
                    const auto &ch_entry = CHANNEL_TABLE[seq[entry_slot]];

                    auto t0 = std::chrono::steady_clock::now();
                    _radio.FastRetune(ch_first.ieee_chan, true);
                    _radio.FastRetune(ch_entry.ieee_chan, true);
                    auto retune_us = std::chrono::duration_cast<std::chrono::microseconds>(
                        std::chrono::steady_clock::now() - t0).count();

                    const uint64_t entry_abs_slot = (c_id - 1) * TOTAL_CHANNELS + entry_slot;
                    last_tuned_abs = entry_abs_slot;

                    const int64_t trap_done_us = static_cast<int64_t>(_log.NowUs());
                    _last_real_hb_us.store(trap_done_us, std::memory_order_release);
                    _band_trap_end_us.store(trap_done_us, std::memory_order_release);
                    _waiting_band_entry.store(true, std::memory_order_release);

                    _log.WriteEvent(
                        "{\"ts_us\":%llu,\"role\":\"rx\",\"event\":\"hop_band_trap\",\"cycle\":%llu,"
                        "\"band\":\"%s\",\"slot\":%u,\"ch\":%u,\"freq_mhz\":%u,\"retune_us\":%lld}\n",
                        static_cast<unsigned long long>(trap_done_us),
                        static_cast<unsigned long long>(c_id),
                        (ch_entry.band_id == 0) ? "2.4G" : "5.0G",
                        entry_slot, ch_entry.ieee_chan, ch_entry.freq_mhz,
                        static_cast<long long>(retune_us));
                    continue;
                }

                const int64_t target_hb_arrival_us = eff_anchor +
                    static_cast<int64_t>((target_abs_slot - anchor_abs) * slot_us);
                const int64_t wake_us = target_hb_arrival_us - pre_arrival_lead_us;
                const int64_t sleep_us = wake_us - static_cast<int64_t>(_log.NowUs());

                if (sleep_us > 250) {
                    std::this_thread::sleep_for(std::chrono::microseconds(sleep_us));
                }

                _engine.BuildCycleSequence(c_id, seq);
                const auto &ch = CHANNEL_TABLE[seq[slot]];

                auto t0 = std::chrono::steady_clock::now();
                _radio.FastRetune(ch.ieee_chan, true);
                auto retune_us = std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - t0).count();

                last_tuned_abs = target_abs_slot;

                _log.WriteEvent(
                    "{\"ts_us\":%llu,\"role\":\"rx\",\"event\":\"hop_lock\",\"cycle\":%llu,"
                    "\"band\":\"%s\",\"slot\":%u,\"ch\":%u,\"freq_mhz\":%u,"
                    "\"retune_us\":%lld,\"tsfl_phase_err_us\":%lld}\n",
                    static_cast<unsigned long long>(_log.NowUs()),
                    static_cast<unsigned long long>(c_id),
                    (ch.band_id == 0) ? "2.4G" : "5.0G",
                    slot, ch.ieee_chan, ch.freq_mhz,
                    static_cast<long long>(retune_us),
                    static_cast<long long>(phase_trim));
            } else {
                last_tuned_abs = UINT64_MAX;
                _waiting_band_entry.store(false, std::memory_order_release);
                _engine.BuildCycleSequence(hunt_cycle, seq);
                uint8_t seq_pos = static_cast<uint8_t>(hunt_cursor);
                const auto &ch = CHANNEL_TABLE[seq[seq_pos]];

                auto t0 = std::chrono::steady_clock::now();
                _radio.FastRetune(ch.ieee_chan, true);
                auto retune_us = std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - t0).count();

                _log.WriteEvent(
                    "{\"ts_us\":%llu,\"role\":\"rx\",\"event\":\"hop_hunt\",\"band\":\"%s\","
                    "\"sweep\":%u,\"cursor\":%u,\"ch\":%u,\"freq_mhz\":%u,\"retune_us\":%lld}\n",
                    static_cast<unsigned long long>(_log.NowUs()),
                    (active_band == 0) ? "2.4G" : "5.0G",
                    sweeps_in_band + 1, seq_pos, ch.ieee_chan, ch.freq_mhz,
                    static_cast<long long>(retune_us));

                --hunt_cursor;
                if (active_band == 0 && hunt_cursor < 0) {
                    hunt_cursor = static_cast<int>(BAND_24G_COUNT) - 1;
                    if (++sweeps_in_band >= 2) {
                        active_band = 1;
                        hunt_cursor = static_cast<int>(TOTAL_CHANNELS) - 1;
                        sweeps_in_band = 0;
                        ++hunt_cycle;
                    }
                } else if (active_band == 1 && hunt_cursor < static_cast<int>(BAND_24G_COUNT)) {
                    hunt_cursor = static_cast<int>(TOTAL_CHANNELS) - 1;
                    if (++sweeps_in_band >= 2) {
                        active_band = 0;
                        hunt_cursor = static_cast<int>(BAND_24G_COUNT) - 1;
                        sweeps_in_band = 0;
                        ++hunt_cycle;
                    }
                }

                std::this_thread::sleep_until(t0 + hunt_dwell);
            }
        }

        _radio.StopRxLoop();
        if (rx_worker.joinable()) rx_worker.join();
    }

    void Stop() {
        _stop.store(true, std::memory_order_release);
        _radio.StopRxLoop();
    }
private:
    void OnRxPacket(const Packet &pkt) {
        if (pkt.RxAtrib.crc_err || pkt.RxAtrib.pkt_rpt_type != RX_PACKET_TYPE::NORMAL_RX) {
            return;
        }

        size_t mpdu_len = pkt.Data.size();
        if (pkt.RxAtrib.fcs_present && mpdu_len >= 4) {
            mpdu_len -= 4;
        }

        constexpr size_t MAC_HDR_LEN = 24;
        if (mpdu_len < MAC_HDR_LEN + 4) return;

        const uint8_t *body = pkt.Data.data() + MAC_HDR_LEN;
        uint32_t magic = 0;
        std::memcpy(&magic, body, sizeof(magic));

        if (magic == 0x4A473156) {
            if (mpdu_len < MAC_HDR_LEN + sizeof(VideoChunkHeader)) return;
            VideoChunkHeader vhdr{};
            std::memcpy(&vhdr, body, sizeof(vhdr));
            if (vhdr.payload_len > 0 &&
                mpdu_len >= MAC_HDR_LEN + sizeof(VideoChunkHeader) + vhdr.payload_len) {

                // Dédoublonnage FEC : ignorer le paquet s'il a déjà été reçu sur le canal précédent
                for (uint32_t s : _seen_seq_ring) {
                    if (s == vhdr.video_seq && vhdr.video_seq != 0) {
                        _rx_fec_saved.fetch_add(1, std::memory_order_relaxed);
                        return;
                    }
                }
                _seen_seq_ring[_seen_seq_cursor] = vhdr.video_seq;
                _seen_seq_cursor = (_seen_seq_cursor + 1) % _seen_seq_ring.size();

                const uint8_t *rtp_ptr = body + sizeof(VideoChunkHeader);
                if (_udp_sock >= 0) {
                    ::sendto(_udp_sock, rtp_ptr, vhdr.payload_len, 0,
                             reinterpret_cast<const sockaddr *>(&_rx_dst_addr),
                             sizeof(_rx_dst_addr));
                }

                const uint64_t now_us = _log.NowUs();
                const uint64_t total_v = _rx_vid_pkts.fetch_add(1, std::memory_order_relaxed) + 1;
                _rx_win_pkts.fetch_add(1, std::memory_order_relaxed);
                _rx_win_bytes.fetch_add(vhdr.payload_len, std::memory_order_relaxed);

                bool seq_gap = false;
                if (_max_vid_seq != 0 && vhdr.video_seq > _max_vid_seq + 1) {
                    const uint64_t gap = vhdr.video_seq - _max_vid_seq - 1;
                    _rx_lost_pkts.fetch_add(gap, std::memory_order_relaxed);
                    _rx_win_lost.fetch_add(gap, std::memory_order_relaxed);
                    seq_gap = true;
                }
                if (vhdr.video_seq > _max_vid_seq) {
                    _max_vid_seq = vhdr.video_seq;
                }

                if (vhdr.payload_len >= 12) {
                    const bool rtp_marker = (rtp_ptr[1] & 0x80) != 0;
                    const uint32_t rtp_ts = (static_cast<uint32_t>(rtp_ptr[4]) << 24) |
                                            (static_cast<uint32_t>(rtp_ptr[5]) << 16) |
                                            (static_cast<uint32_t>(rtp_ptr[6]) << 8)  |
                                             static_cast<uint32_t>(rtp_ptr[7]);

                    if (!_has_active_frame) {
                        _cur_rtp_ts = rtp_ts;
                        _cur_frame_corrupt = seq_gap;
                        _has_active_frame = true;
                    } else if (rtp_ts != _cur_rtp_ts) {
                        _rx_bad_frames.fetch_add(1, std::memory_order_relaxed);
                        _rx_win_bad_frames.fetch_add(1, std::memory_order_relaxed);
                        _cur_rtp_ts = rtp_ts;
                        _cur_frame_corrupt = seq_gap;
                    } else if (seq_gap) {
                        _cur_frame_corrupt = true;
                    }

                    if (rtp_marker) {
                        if (!_cur_frame_corrupt) {
                            _rx_good_frames.fetch_add(1, std::memory_order_relaxed);
                            _rx_win_good_frames.fetch_add(1, std::memory_order_relaxed);
                            if (_last_good_frame_us != 0 && now_us > _last_good_frame_us) {
                                const uint64_t frame_gap_us = now_us - _last_good_frame_us;
                                uint64_t prev_max = _rx_win_max_gap_us.load(std::memory_order_relaxed);
                                if (frame_gap_us > prev_max) {
                                    _rx_win_max_gap_us.store(frame_gap_us, std::memory_order_relaxed);
                                }
                            }
                            _last_good_frame_us = now_us;
                        } else {
                            _rx_bad_frames.fetch_add(1, std::memory_order_relaxed);
                            _rx_win_bad_frames.fetch_add(1, std::memory_order_relaxed);
                        }
                        _has_active_frame = false;
                    }
                }

                uint64_t win_start = _rx_win_start_us.load(std::memory_order_relaxed);
                if (win_start == 0) {
                    _rx_win_start_us.store(now_us, std::memory_order_relaxed);
                } else if (now_us - win_start >= 500000) {
                    const uint64_t dt_win_us   = now_us - win_start;
                    const uint64_t bytes       = _rx_win_bytes.exchange(0, std::memory_order_relaxed);
                    const uint64_t win_pkts    = _rx_win_pkts.exchange(0, std::memory_order_relaxed);
                    const uint64_t win_lost    = _rx_win_lost.exchange(0, std::memory_order_relaxed);
                    const uint64_t win_good_f  = _rx_win_good_frames.exchange(0, std::memory_order_relaxed);
                    const uint64_t win_bad_f   = _rx_win_bad_frames.exchange(0, std::memory_order_relaxed);
                    const uint64_t max_gap_us  = _rx_win_max_gap_us.exchange(0, std::memory_order_relaxed);
                    _rx_win_start_us.store(now_us, std::memory_order_relaxed);

                    const double rx_rate_kbps =
                        (static_cast<double>(bytes) * 8000.0) / static_cast<double>(dt_win_us);

                    const uint64_t lost     = _rx_lost_pkts.load(std::memory_order_relaxed);
                    const uint64_t expected = total_v + lost;
                    const double loss_pct   = (expected > 0)
                        ? (100.0 * static_cast<double>(lost) / static_cast<double>(expected))
                        : 0.0;

                    const uint64_t win_expected = win_pkts + win_lost;
                    const double win_loss_pct   = (win_expected > 0)
                        ? (100.0 * static_cast<double>(win_lost) / static_cast<double>(win_expected))
                        : 0.0;

                    const uint64_t tot_good_f = _rx_good_frames.load(std::memory_order_relaxed);
                    const uint64_t tot_bad_f  = _rx_bad_frames.load(std::memory_order_relaxed);
                    const uint64_t fec_dups   = _rx_fec_saved.load(std::memory_order_relaxed);
                    const double real_fps     = (static_cast<double>(win_good_f) * 1000000.0) / static_cast<double>(dt_win_us);
                    const double max_gap_ms   = static_cast<double>(max_gap_us) / 1000.0;

                    _log.WriteEvent(
                        "{\"ts_us\":%llu,\"role\":\"rx\",\"event\":\"vid_rx\",\"total_pkts\":%llu,"
                        "\"lost_pkts\":%llu,\"fec_dups\":%llu,\"loss_pct\":%.2f,\"win_loss_pct\":%.2f,"
                        "\"rx_rate_kbps\":%.1f,\"good_frames\":%llu,\"bad_frames\":%llu,"
                        "\"win_good_f\":%llu,\"win_bad_f\":%llu,\"real_fps\":%.1f,\"max_gap_ms\":%.1f,"
                        "\"last_seq\":%u,\"rssi_a\":%u,\"snr_a\":%d}\n",
                        static_cast<unsigned long long>(now_us),
                        static_cast<unsigned long long>(total_v),
                        static_cast<unsigned long long>(lost),
                        static_cast<unsigned long long>(fec_dups),
                        loss_pct, win_loss_pct, rx_rate_kbps,
                        static_cast<unsigned long long>(tot_good_f),
                        static_cast<unsigned long long>(tot_bad_f),
                        static_cast<unsigned long long>(win_good_f),
                        static_cast<unsigned long long>(win_bad_f),
                        real_fps, max_gap_ms,
                        vhdr.video_seq,
                        pkt.RxAtrib.rssi[0], pkt.RxAtrib.snr[0]);
                }
            }
            return;
        }
        if (magic != 0x4A473148 || mpdu_len < MAC_HDR_LEN + sizeof(HeartbeatPayload)) {
            return;
        }

        HeartbeatPayload hb{};
        std::memcpy(&hb, body, sizeof(hb));
        if (hb.cycle_id == 0) return;

        const bool is_band_transition_slot =
            (hb.slot_idx == 0 || hb.slot_idx == 1 ||
             hb.slot_idx == BAND_24G_COUNT || hb.slot_idx == BAND_24G_COUNT + 1);

        const bool was_locked = _locked.load(std::memory_order_acquire);
        if (was_locked && is_band_transition_slot) {
            return;
        }

        const uint64_t rx_host_us  = _log.NowUs();
        const uint64_t rx_abs_slot = (hb.cycle_id - 1) * TOTAL_CHANNELS + hb.slot_idx;
        const uint32_t hw_tsfl     = pkt.RxAtrib.tsfl;
        const int64_t  slot_us     = _slot_duration_us.load(std::memory_order_acquire);

        const bool was_trapped = _waiting_band_entry.exchange(false, std::memory_order_acq_rel);

        int64_t raw_err_us = 0;
        int64_t filtered_err_us = _tsfl_phase_err_us.load(std::memory_order_acquire);

        if (!_tsfl_ref_valid.exchange(true, std::memory_order_acq_rel) || was_trapped) {
            _ref_tsfl.store(hw_tsfl, std::memory_order_release);
            _ref_abs_slot.store(rx_abs_slot, std::memory_order_release);
            filtered_err_us = 0;
            _tsfl_phase_err_us.store(0, std::memory_order_release);
        } else if (!is_band_transition_slot) {
            const uint32_t dt_tsfl_u32 = hw_tsfl - _ref_tsfl.load(std::memory_order_acquire);
            const uint64_t d_slots     = rx_abs_slot - _ref_abs_slot.load(std::memory_order_acquire);
            const int64_t  expected_dt = static_cast<int64_t>(d_slots) * slot_us;

            raw_err_us = static_cast<int64_t>(dt_tsfl_u32) - expected_dt;

            if (raw_err_us > -3500 && raw_err_us < 3500) {
                filtered_err_us = (3 * filtered_err_us + raw_err_us) / 4;
                _tsfl_phase_err_us.store(filtered_err_us, std::memory_order_release);
            }
            _ref_tsfl.store(hw_tsfl, std::memory_order_release);
            _ref_abs_slot.store(rx_abs_slot, std::memory_order_release);
        }

        _last_real_hb_us.store(static_cast<int64_t>(rx_host_us), std::memory_order_release);

        if (!was_locked || was_trapped || !is_band_transition_slot) {
            constexpr int64_t USB_REAP_LATENCY_US = 350;
            _anchor_abs_slot.store(rx_abs_slot, std::memory_order_release);
            _anchor_time_us.store(static_cast<int64_t>(rx_host_us) - USB_REAP_LATENCY_US, std::memory_order_release);
        }
        _locked.store(true, std::memory_order_release);

        _log.WriteEvent(
            "{\"ts_us\":%llu,\"role\":\"rx\",\"event\":\"hb_hit\",\"cycle\":%llu,"
            "\"band\":\"%s\",\"slot\":%u,\"ch\":%u,\"phy\":{\"stbc\":%u,\"sgi\":%u,"
            "\"rssi_a\":%u,\"rssi_b\":%u,\"snr_a\":%d,\"tsfl\":%u,"
            "\"tsfl_raw_err_us\":%lld,\"tsfl_filt_err_us\":%lld}}\n",
            static_cast<unsigned long long>(rx_host_us),
            static_cast<unsigned long long>(hb.cycle_id),
            (hb.band_id == 0) ? "2.4G" : "5.0G",
            hb.slot_idx, hb.ieee_chan,
            pkt.RxAtrib.stbc, pkt.RxAtrib.sgi,
            pkt.RxAtrib.rssi[0], pkt.RxAtrib.rssi[1],
            pkt.RxAtrib.snr[0], hw_tsfl,
            static_cast<long long>(raw_err_us),
            static_cast<long long>(filtered_err_us));
    }

    IRadio &_radio;
    JsonTraceLogger &_log;
    FhssSequenceEngine _engine;
    int _udp_sock = -1;
    sockaddr_in _rx_dst_addr{};
    std::mutex _tx_q_mu;
    std::deque<std::vector<uint8_t>> _tx_queue;
    std::atomic<uint64_t> _udp_in_pkts{0};
    std::atomic<uint64_t> _udp_drop_p_pkts{0};
    std::atomic<uint64_t> _udp_drop_key_pkts{0};
    std::atomic<uint64_t> _rx_vid_pkts{0};
    std::atomic<uint64_t> _rx_lost_pkts{0};
    std::atomic<uint64_t> _rx_fec_saved{0};
    std::atomic<uint64_t> _rx_win_pkts{0};
    std::atomic<uint64_t> _rx_win_lost{0};
    std::atomic<uint64_t> _rx_win_bytes{0};
    std::atomic<uint64_t> _rx_win_start_us{0};

    std::array<uint32_t, 256> _seen_seq_ring{};
    size_t   _seen_seq_cursor{0};
    uint32_t _max_vid_seq{0};

    bool     _has_active_frame{false};
    bool     _cur_frame_corrupt{false};
    uint32_t _cur_rtp_ts{0};
    uint64_t _last_good_frame_us{0};
    std::atomic<uint64_t> _rx_good_frames{0};
    std::atomic<uint64_t> _rx_bad_frames{0};
    std::atomic<uint64_t> _rx_win_good_frames{0};
    std::atomic<uint64_t> _rx_win_bad_frames{0};
    std::atomic<uint64_t> _rx_win_max_gap_us{0};

    std::atomic<bool>     _stop{false};
    std::atomic<bool>     _locked{false};
    std::atomic<bool>     _waiting_band_entry{false};
    std::atomic<int64_t>  _band_trap_end_us{0};
    std::atomic<bool>     _tsfl_ref_valid{false};
    std::atomic<uint32_t> _ref_tsfl{0};
    std::atomic<uint64_t> _ref_abs_slot{0};
    std::atomic<int64_t>  _tsfl_phase_err_us{0};
    std::atomic<int64_t>  _slot_duration_us{20000};
    std::atomic<uint64_t> _anchor_abs_slot{0};
    std::atomic<int64_t>  _anchor_time_us{0};
    std::atomic<int64_t>  _last_real_hb_us{0};
};
static Jaguar1FhssFpvTransceiver *g_xcvr = nullptr;

static void on_signal(int) {
    g_devourer_should_stop = true;
    if (g_xcvr) g_xcvr->Stop();
}

static void usb_event_loop(libusb_context *ctx) {
    while (!g_devourer_should_stop) {
        struct timeval tv{0, 100000};
        libusb_handle_events_timeout_completed(ctx, &tv, nullptr);
    }
}

int main(int argc, char **argv) {
    if (argc < 2 || (std::strcmp(argv[1], "tx") != 0 && std::strcmp(argv[1], "rx") != 0)) {
        std::fprintf(stderr, "Usage TX: %s tx [port_udp] [fichier_trace.jsonl] [power_index_0_63]\n", argv[0]);
        std::fprintf(stderr, "Usage RX: %s rx [port_udp] [fichier_trace.jsonl] [pre_lead_us] [band_timeout_ms]\n", argv[0]);
        return 1;
    }

    const bool is_tx = (std::strcmp(argv[1], "tx") == 0);
    const uint16_t udp_port = (argc >= 3) ? static_cast<uint16_t>(std::atoi(argv[2])) : (is_tx ? 5000 : 5001);
    const char *json_path = (argc >= 4) ? argv[3] : (is_tx ? "trace_tx.jsonl" : "trace_rx.jsonl");

    std::optional<int> cmd_power_idx;
    int64_t rx_pre_lead_us = 4500;
    int64_t rx_band_timeout_us = 180000;

    if (is_tx && argc >= 5) {
        int val = std::atoi(argv[4]);
        if (val < 0) val = 0;
        if (val > 63) val = 63;
        cmd_power_idx = val;
    } else if (!is_tx) {
        if (argc >= 5) rx_pre_lead_us = std::max<int64_t>(1000, std::atoi(argv[4]));
        if (argc >= 6) rx_band_timeout_us = std::max<int64_t>(50, std::atoi(argv[5])) * 1000LL;
    }

    constexpr uint16_t TARGET_VID = 0x0b05; // ASUS USB-AC56 (RTL8812AU / Jaguar1)
    constexpr uint16_t TARGET_PID = 0x17d2;
    constexpr uint64_t SECRET_K0  = 0x0123456789ABCDEFULL;
    constexpr uint64_t SECRET_K1  = 0xFEDCBA9876543210ULL;

    auto logger = std::make_shared<Logger>();
    devourer::DeviceSession session{logger};

    libusb_context *context = nullptr;
    if (libusb_init(&context) < 0) {
        std::fprintf(stderr, "[ERR] Echec libusb_init\n");
        return 1;
    }
    session.adopt_context(context);

    libusb_device_handle *handle = libusb_open_device_with_vid_pid(context, TARGET_VID, TARGET_PID);
    if (!handle) {
        std::fprintf(stderr, "[ERR] Adaptateur 0b05:17d2 introuvable\n");
        return 1;
    }

    std::shared_ptr<devourer::UsbDeviceLock> usb_lock;
    int rc = devourer::claim_interface_reset_reopen(
        context, handle, logger,
        std::getenv("DEVOURER_SKIP_RESET") == nullptr,
        usb_lock);
    session.adopt_handle(handle);
    if (rc != 0) {
        std::fprintf(stderr, "[ERR] Echec claim_interface_reset_reopen (rc=%d)\n", rc);
        return 1;
    }
    session.adopt_lock(usb_lock);

    devourer::DeviceConfig cfg{};
    cfg.rx.rx_mode                 = devourer::RxMode::Async;
    cfg.rx.urbs                    = 8;
    cfg.tx.retry_limit             = 0;
    cfg.tuning.disable_cca         = is_tx;
    cfg.tuning.disable_iqk         = true;
    cfg.tuning.teardown_power_down = true;

    if (cmd_power_idx.has_value()) {
        cfg.tx.power_index       = *cmd_power_idx;
        cfg.tuning.txpwr_by_rate = false;
    } else {
        cfg.tuning.txpwr_by_rate = true; // Tables eFuse natives sans limite réglementaire
    }

    WiFiDriver wifi_driver{logger};
    auto owned_device = wifi_driver.CreateRadio(handle, nullptr, usb_lock, cfg);
    if (!owned_device) {
        std::fprintf(stderr, "[ERR] Driver Jaguar1 indisponible dans libdevourer.a\n");
        return 1;
    }
    session.adopt_device(std::move(owned_device));
    IRadio *radio = session.device();

    SelectedChannel init_ch{};
    init_ch.Channel      = 1;
    init_ch.ChannelWidth = CHANNEL_WIDTH_20;
    radio->InitWrite(init_ch);

    std::thread usb_thread(usb_event_loop, context);

    JsonTraceLogger json_log(json_path);
    Jaguar1FhssFpvTransceiver xcvr(*radio, json_log, SECRET_K0, SECRET_K1);
    g_xcvr = &xcvr;
    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);

    if (!xcvr.VerifyHardwareCaps(is_tx ? "tx" : "rx")) {
        std::fprintf(stderr, "[ERR] STBC/SGI non disponible sur cet adaptateur\n");
        g_devourer_should_stop = true;
        if (usb_thread.joinable()) usb_thread.join();
        radio->Stop();
        session.close();
        return 1;
    }

    if (is_tx) {
        std::printf("[INFO] Mode TX FEC actif (0b05:17d2, UDP %u, power=%s) -> '%s'\n",
                    udp_port, cmd_power_idx ? std::to_string(*cmd_power_idx).c_str() : "eFuse", json_path);
        xcvr.RunTx(std::chrono::milliseconds(20), udp_port);
    } else {
        std::printf("[INFO] Mode RX FEC actif (0b05:17d2, UDP %u, lead=%lldus, timeout=%lldms) -> '%s'\n",
                    udp_port, static_cast<long long>(rx_pre_lead_us),
                    static_cast<long long>(rx_band_timeout_us / 1000), json_path);
        xcvr.RunRx(std::chrono::milliseconds(20), udp_port, rx_pre_lead_us, rx_band_timeout_us);
    }

    g_devourer_should_stop = true;
    if (usb_thread.joinable()) usb_thread.join();
    radio->Stop();
    session.close();
    return 0;
}

