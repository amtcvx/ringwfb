/*
g++ -std=c++20 -O3 fhss_jaguar1_fpv_fec.cpp -I../devourer/src -I ../devourer/examples/common ../devourer/build/libdevourer.a $(pkg-config --cflags --libs libusb-1.0) -lpthread -o fhss_jaguar1_fpv_fec

sans ordre de démarrage

./fhss_jaguar1_fpv_fec tx 5000
=> trace_tx.jsonl
(./fhss_jaguar1 tx /tmp/my_tx_run.jsonl)

gst-launch-1.0 \
  videotestsrc is-live=true ! \
  video/x-raw,format=I420,width=1280,height=720,framerate=30/1 ! \
  x265enc tune=zerolatency speed-preset=ultrafast bitrate=3000 key-int-max=15 \
    option-string="open-gop=0:scenecut=0:bframes=0:repeat-headers=1:vbv-maxrate=3000:vbv-bufsize=450" ! \
  rtph265pay config-interval=1 mtu=1400 ! \
  udpsink host=127.0.0.1 port=5000 sync=false async=false

./fhss_jaguar1_fpv_fec rx 5001
=> trace_rx.jsonl
(./fhss_jaguar1 rx /tmp/my_rx_run.jsonl)

gst-launch-1.0 \
  udpsrc port=5001 caps="application/x-rtp,media=video,clock-rate=90000,encoding-name=H265,payload=96" ! \
  rtpjitterbuffer latency=60 drop-on-latency=true ! \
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
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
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
constexpr uint8_t FEC_K         = 8;
constexpr uint8_t FEC_R         = 2;
constexpr uint8_t FEC_N         = FEC_K + FEC_R;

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
static inline uint8_t gf256_mul(uint8_t a, uint8_t b) {
    uint8_t p = 0;
    for (int i = 0; i < 8; ++i) {
        if (b & 1) p ^= a;
        bool hi = (a & 0x80) != 0;
        a <<= 1;
        if (hi) a ^= 0x1D; // Polynôme primitif x^8 + x^4 + x^3 + x^2 + 1
        b >>= 1;
    }
    return p;
}

static inline uint8_t gf256_pow2(int exp) {
    uint8_t r = 1;
    for (int i = 0; i < exp; ++i) r = gf256_mul(r, 2);
    return r;
}

static inline uint8_t gf256_inv(uint8_t a) {
    if (a == 0) return 0;
    uint8_t r = 1;
    uint8_t base = a;
    uint8_t exp = 254;
    while (exp > 0) {
        if (exp & 1) r = gf256_mul(r, base);
        base = gf256_mul(base, base);
        exp >>= 1;
    }
    return r;
}

static inline uint16_t gf256_mul16(uint16_t val, uint8_t coeff) {
    uint8_t lo = gf256_mul(static_cast<uint8_t>(val & 0xFF), coeff);
    uint8_t hi = gf256_mul(static_cast<uint8_t>((val >> 8) & 0xFF), coeff);
    return static_cast<uint16_t>(lo) | (static_cast<uint16_t>(hi) << 8);
}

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
    uint8_t  mcs_index  = 1;                        // MCS 1 pour Heartbeat, MCS 4 pour Vidéo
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
    uint32_t block_id    = 0;
    uint8_t  block_idx   = 0; // 0..7 = données RTP, 8 = P0 (XOR), 9 = P1 (GF256)
    uint16_t payload_len = 0; // Taille réelle (ou parité de taille)
    uint16_t air_len     = 0; // Taille transmise sur l'interface radio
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

struct FecRxBlock {
    uint32_t block_id = 0;
    bool     present[FEC_N]{};
    bool     emitted[FEC_K]{};
    uint16_t orig_len[FEC_N]{};
    uint16_t buf_len[FEC_N]{};
    uint8_t  data[FEC_N][MAX_RTP_MTU]{};
};
class Jaguar1FhssFpvFecTransceiver {
public:
    Jaguar1FhssFpvFecTransceiver(IRadio &radio, JsonTraceLogger &logger, uint64_t k0, uint64_t k1)
        : _radio(radio), _log(logger), _engine(k0, k1) {}

    ~Jaguar1FhssFpvFecTransceiver() {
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

        std::thread udp_reader([this]() {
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
                    if (_tx_queue.size() >= 120) {
                        _tx_queue.pop_front();
                        _udp_drop_pkts.fetch_add(1, std::memory_order_relaxed);
                    }
                    _tx_queue.emplace_back(buf.begin(), buf.begin() + n);
                }
            }
        });

        struct TxAirItem {
            uint32_t block_id;
            uint8_t  block_idx;
            uint16_t payload_len;
            uint64_t ready_slot;
            std::vector<uint8_t> data;
        };

        std::deque<TxAirItem> air_queue;
        uint32_t cur_block_id   = 1;
        uint8_t  cur_block_idx  = 0;
        uint16_t p0_xor_len     = 0;
        uint16_t p1_gf_len      = 0;
        uint16_t parity_max_len = 0;
        std::array<uint8_t, MAX_RTP_MTU> p0_buf{};
        std::array<uint8_t, MAX_RTP_MTU> p1_buf{};

        uint64_t cycle_id = 1;
        uint64_t global_slot = 0;
        uint8_t  seq[TOTAL_CHANNELS];
        VideoAirFrame vframe{};
        vframe.rtap.mcs_index = 4; // MCS 4 (16-QAM 3/4, STBC + SGI)

        uint64_t rate_win_start_us = _log.NowUs();
        uint64_t rate_win_bytes    = 0;
        double   last_tx_rate_kbps = 0.0;

        while (!_stop.load(std::memory_order_acquire)) {
            _engine.BuildCycleSequence(cycle_id, seq);
            auto band_epoch = std::chrono::steady_clock::now();
            uint64_t band_slot_offset = 0;

            for (uint8_t slot = 0; slot < TOTAL_CHANNELS && !_stop.load(std::memory_order_acquire); ++slot, ++global_slot) {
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

                {
                    std::lock_guard<std::mutex> lk(_tx_q_mu);
                    while (!_tx_queue.empty() && air_queue.size() < 48) {
                        std::vector<uint8_t> rtp = std::move(_tx_queue.front());
                        _tx_queue.pop_front();

                        const uint16_t plen  = static_cast<uint16_t>(rtp.size());
                        const uint8_t  coeff = gf256_pow2(cur_block_idx);

                        p0_xor_len ^= plen;
                        p1_gf_len  ^= gf256_mul16(plen, coeff);
                        if (plen > parity_max_len) parity_max_len = plen;

                        for (size_t i = 0; i < plen; ++i) {
                            p0_buf[i] ^= rtp[i];
                            p1_buf[i] ^= gf256_mul(rtp[i], coeff);
                        }

                        air_queue.push_back(TxAirItem{cur_block_id, cur_block_idx, plen, global_slot, std::move(rtp)});
                        ++cur_block_idx;

                        if (cur_block_idx == FEC_K) {
                            std::vector<uint8_t> v_p0(p0_buf.begin(), p0_buf.begin() + parity_max_len);
                            std::vector<uint8_t> v_p1(p1_buf.begin(), p1_buf.begin() + parity_max_len);
                            air_queue.push_back(TxAirItem{cur_block_id, FEC_K, p0_xor_len, global_slot + 1, std::move(v_p0)});
                            air_queue.push_back(TxAirItem{cur_block_id, FEC_K + 1, p1_gf_len, global_slot + 2, std::move(v_p1)});

                            ++cur_block_id;
                            cur_block_idx  = 0;
                            p0_xor_len     = 0;
                            p1_gf_len      = 0;
                            parity_max_len = 0;
                            p0_buf.fill(0);
                            p1_buf.fill(0);
                        }
                    }
                }

                uint32_t vid_pkts_sent  = 0;
                uint32_t vid_bytes_sent = 0;
                if (!is_slow_slot) {
                    const auto slot_deadline = band_epoch + slot_duration * (band_slot_offset + 1);
                    while (vid_pkts_sent < 14 && !air_queue.empty() &&
                           std::chrono::steady_clock::now() + std::chrono::milliseconds(3) < slot_deadline) {
                        auto it = air_queue.begin();
                        while (it != air_queue.end() && it->ready_slot > global_slot) {
                            ++it;
                        }
                        if (it == air_queue.end()) break;

                        TxAirItem item = std::move(*it);
                        air_queue.erase(it);

                        const uint16_t alen    = static_cast<uint16_t>(item.data.size());
                        vframe.hdr.block_id    = item.block_id;
                        vframe.hdr.block_idx   = item.block_idx;
                        vframe.hdr.payload_len = item.payload_len;
                        vframe.hdr.air_len     = alen;
                        std::memcpy(vframe.rtp_data, item.data.data(), alen);

                        const size_t total_air_len = sizeof(VideoAirFrame) - MAX_RTP_MTU + alen;
                        if (_radio.send_packet(reinterpret_cast<const uint8_t *>(&vframe), total_air_len)) {
                            ++vid_pkts_sent;
                            if (item.block_idx < FEC_K) {
                                vid_bytes_sent += item.payload_len;
                            }
                        }
                    }
                }

                const uint64_t now_us = _log.NowUs();
                rate_win_bytes += vid_bytes_sent;
                const uint64_t dt_us = now_us - rate_win_start_us;
                if (dt_us >= 500000) {
                    last_tx_rate_kbps = (static_cast<double>(rate_win_bytes) * 8000.0) / static_cast<double>(dt_us);
                    rate_win_bytes    = 0;
                    rate_win_start_us = now_us;
                }

                const uint64_t in_pkts   = _udp_in_pkts.load(std::memory_order_relaxed);
                const uint64_t drop_pkts = _udp_drop_pkts.load(std::memory_order_relaxed);
                const double udp_drop_pct = (in_pkts > 0)
                    ? (100.0 * static_cast<double>(drop_pkts) / static_cast<double>(in_pkts))
                    : 0.0;

                _log.WriteEvent(
                    "{\"ts_us\":%llu,\"role\":\"tx\",\"event\":\"hop_tx\",\"cycle\":%llu,"
                    "\"band\":\"%s\",\"slot\":%u,\"ch\":%u,\"freq_mhz\":%u,"
                    "\"retune_us\":%lld,\"hb_sent\":%s,\"vid_pkts\":%u,\"vid_bytes\":%u,"
                    "\"tx_rate_kbps\":%.1f,\"udp_drop_pct\":%.2f}\n",
                    static_cast<unsigned long long>(now_us),
                    static_cast<unsigned long long>(cycle_id),
                    (ch.band_id == 0) ? "2.4G" : "5.0G",
                    slot, ch.ieee_chan, ch.freq_mhz,
                    static_cast<long long>(retune_us),
                    ok ? "true" : "false",
                    vid_pkts_sent, vid_bytes_sent,
                    last_tx_rate_kbps, udp_drop_pct);

                ++band_slot_offset;
                std::this_thread::sleep_until(band_epoch + slot_duration * band_slot_offset);
            }
            ++cycle_id;
        }

        if (udp_reader.joinable()) udp_reader.join();
    }
    void RunRx(std::chrono::microseconds tx_slot_duration, uint16_t udp_out_port) {
        if (!InitUdpBridge(false, udp_out_port)) return;

        const int64_t slot_us    = tx_slot_duration.count();
        const auto    hunt_dwell = tx_slot_duration / 2;
        constexpr int64_t PRE_ARRIVAL_LEAD_US = 4500;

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
                const uint64_t anchor_abs  = _anchor_abs_slot.load(std::memory_order_acquire);
                const int64_t  anchor_us   = _anchor_time_us.load(std::memory_order_acquire);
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
                    std::this_thread::sleep_for(std::chrono::microseconds(500));
                    continue;
                }

                const int64_t  eff_anchor = anchor_us + phase_trim;
                const int64_t  elapsed_us = (now_us > eff_anchor) ? (now_us - eff_anchor) : 0;
                uint64_t target_abs_slot  = anchor_abs + static_cast<uint64_t>(elapsed_us / slot_us);

                if (target_abs_slot <= anchor_abs || (last_tuned_abs != UINT64_MAX && target_abs_slot <= last_tuned_abs)) {
                    target_abs_slot = (last_tuned_abs != UINT64_MAX && last_tuned_abs >= anchor_abs)
                                          ? (last_tuned_abs + 1)
                                          : (anchor_abs + 1);
                }

                const uint64_t c_id = (target_abs_slot / TOTAL_CHANNELS) + 1;
                const uint8_t  slot = static_cast<uint8_t>(target_abs_slot % TOTAL_CHANNELS);

                if (slot == 0 || slot == BAND_24G_COUNT) {
                    _engine.BuildCycleSequence(c_id, seq);
                    const uint8_t entry_slot = static_cast<uint8_t>(slot + 2);
                    const auto &ch_first = CHANNEL_TABLE[seq[slot]];
                    const auto &ch_entry = CHANNEL_TABLE[seq[entry_slot]];

                    auto t0 = std::chrono::steady_clock::now();
                    _radio.FastRetune(ch_first.ieee_chan, true);
                    _radio.FastRetune(ch_entry.ieee_chan, true);
                    auto retune_us = std::chrono::duration_cast<std::chrono::microseconds>(
                        std::chrono::steady_clock::now() - t0).count();

                    const uint64_t entry_abs_slot = (c_id - 1) * TOTAL_CHANNELS + entry_slot;
                    last_tuned_abs = entry_abs_slot;

                    _last_real_hb_us.store(static_cast<int64_t>(_log.NowUs()), std::memory_order_release);
                    _waiting_band_entry.store(true, std::memory_order_release);

                    _log.WriteEvent(
                        "{\"ts_us\":%llu,\"role\":\"rx\",\"event\":\"hop_band_trap\",\"cycle\":%llu,"
                        "\"band\":\"%s\",\"slot\":%u,\"ch\":%u,\"freq_mhz\":%u,\"retune_us\":%lld}\n",
                        static_cast<unsigned long long>(_log.NowUs()),
                        static_cast<unsigned long long>(c_id),
                        (ch_entry.band_id == 0) ? "2.4G" : "5.0G",
                        entry_slot, ch_entry.ieee_chan, ch_entry.freq_mhz,
                        static_cast<long long>(retune_us));
                    continue;
                }

                const int64_t target_hb_arrival_us = eff_anchor +
                    static_cast<int64_t>((target_abs_slot - anchor_abs) * slot_us);
                const int64_t wake_us = target_hb_arrival_us - PRE_ARRIVAL_LEAD_US;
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
    void EmitRtpToGstreamer(const uint8_t *rtp_ptr, uint16_t len, uint32_t seq_num,
                            bool recovered, uint8_t rssi, int8_t snr) {
        if (len == 0 || len > MAX_RTP_MTU) return;
        if (_udp_sock >= 0) {
            ::sendto(_udp_sock, rtp_ptr, len, 0,
                     reinterpret_cast<const sockaddr *>(&_rx_dst_addr),
                     sizeof(_rx_dst_addr));
        }

        const uint64_t now_us = _log.NowUs();
        const uint64_t total_v = _rx_vid_pkts.fetch_add(1, std::memory_order_relaxed) + 1;
        if (recovered) {
            _rx_fec_rec_pkts.fetch_add(1, std::memory_order_relaxed);
        }
        _rx_win_pkts.fetch_add(1, std::memory_order_relaxed);
        _rx_win_bytes.fetch_add(len, std::memory_order_relaxed);

        uint32_t prev_seq = _last_vid_seq.exchange(seq_num, std::memory_order_relaxed);
        if (prev_seq != 0 && seq_num > prev_seq + 1) {
            const uint64_t gap = seq_num - prev_seq - 1;
            _rx_lost_pkts.fetch_add(gap, std::memory_order_relaxed);
            _rx_win_lost.fetch_add(gap, std::memory_order_relaxed);
        }

        uint64_t win_start = _rx_win_start_us.load(std::memory_order_relaxed);
        if (win_start == 0) {
            _rx_win_start_us.store(now_us, std::memory_order_relaxed);
        } else if (now_us - win_start >= 500000) {
            const uint64_t bytes    = _rx_win_bytes.exchange(0, std::memory_order_relaxed);
            const uint64_t win_pkts = _rx_win_pkts.exchange(0, std::memory_order_relaxed);
            const uint64_t win_lost = _rx_win_lost.exchange(0, std::memory_order_relaxed);
            _rx_win_start_us.store(now_us, std::memory_order_relaxed);

            const double rx_rate_kbps =
                (static_cast<double>(bytes) * 8000.0) / static_cast<double>(now_us - win_start);

            const uint64_t lost     = _rx_lost_pkts.load(std::memory_order_relaxed);
            const uint64_t fec_rec  = _rx_fec_rec_pkts.load(std::memory_order_relaxed);
            const uint64_t expected = total_v + lost;
            const double loss_pct   = (expected > 0)
                ? (100.0 * static_cast<double>(lost) / static_cast<double>(expected))
                : 0.0;

            const uint64_t win_expected = win_pkts + win_lost;
            const double win_loss_pct   = (win_expected > 0)
                ? (100.0 * static_cast<double>(win_lost) / static_cast<double>(win_expected))
                : 0.0;

            _log.WriteEvent(
                "{\"ts_us\":%llu,\"role\":\"rx\",\"event\":\"vid_rx\",\"total_pkts\":%llu,"
                "\"fec_rec_pkts\":%llu,\"lost_pkts\":%llu,\"loss_pct\":%.2f,\"win_loss_pct\":%.2f,"
                "\"rx_rate_kbps\":%.1f,\"last_seq\":%u,\"rssi_a\":%u,\"snr_a\":%d}\n",
                static_cast<unsigned long long>(now_us),
                static_cast<unsigned long long>(total_v),
                static_cast<unsigned long long>(fec_rec),
                static_cast<unsigned long long>(lost),
                loss_pct, win_loss_pct, rx_rate_kbps,
                seq_num, rssi, snr);
        }
    }
    void ProcessFecVideoChunk(const VideoChunkHeader &vhdr, const uint8_t *rtp_ptr,
                              uint8_t rssi, int8_t snr) {
        if (vhdr.block_id == 0 || vhdr.block_idx >= FEC_N || vhdr.air_len > MAX_RTP_MTU) {
            return;
        }

        FecRxBlock *blk = nullptr;
        for (auto &slot_blk : _fec_blocks) {
            if (slot_blk.block_id == vhdr.block_id) {
                blk = &slot_blk;
                break;
            }
        }
        if (!blk) {
            blk = &_fec_blocks[_fec_ring_cursor % _fec_blocks.size()];
            ++_fec_ring_cursor;
            std::memset(blk, 0, sizeof(FecRxBlock));
            blk->block_id = vhdr.block_id;
        }

        if (!blk->present[vhdr.block_idx]) {
            blk->present[vhdr.block_idx]  = true;
            blk->orig_len[vhdr.block_idx] = vhdr.payload_len;
            blk->buf_len[vhdr.block_idx]  = vhdr.air_len;
            std::memcpy(blk->data[vhdr.block_idx], rtp_ptr, vhdr.air_len);
        }

        // 1. Émission directe si paquet de données (0..7)
        if (vhdr.block_idx < FEC_K && !blk->emitted[vhdr.block_idx]) {
            blk->emitted[vhdr.block_idx] = true;
            const uint32_t seq_num = (vhdr.block_id - 1) * FEC_K + vhdr.block_idx + 1;
            EmitRtpToGstreamer(blk->data[vhdr.block_idx], blk->orig_len[vhdr.block_idx],
                               seq_num, false, rssi, snr);
        }

        int miss[FEC_K];
        int missing_cnt = 0;
        for (uint8_t i = 0; i < FEC_K; ++i) {
            if (!blk->present[i]) {
                miss[missing_cnt++] = i;
            }
        }

        const bool has_p0 = blk->present[FEC_K];
        const bool has_p1 = blk->present[FEC_K + 1];

        // 2. Cas A : 1 seul paquet manquant (résolution avec P0 ou P1)
        if (missing_cnt == 1 && (has_p0 || has_p1)) {
            const uint8_t m = static_cast<uint8_t>(miss[0]);
            if (blk->emitted[m]) return;

            if (has_p0) {
                uint16_t rec_len = blk->orig_len[FEC_K];
                std::array<uint8_t, MAX_RTP_MTU> rec_data{};
                std::memcpy(rec_data.data(), blk->data[FEC_K], blk->buf_len[FEC_K]);

                for (uint8_t i = 0; i < FEC_K; ++i) {
                    if (i == m) continue;
                    rec_len ^= blk->orig_len[i];
                    for (uint16_t b = 0; b < blk->buf_len[i]; ++b) {
                        rec_data[b] ^= blk->data[i][b];
                    }
                }
                if (rec_len > 0 && rec_len <= MAX_RTP_MTU) {
                    blk->present[m]  = true;
                    blk->emitted[m]  = true;
                    blk->orig_len[m] = rec_len;
                    blk->buf_len[m]  = rec_len;
                    std::memcpy(blk->data[m], rec_data.data(), rec_len);
                    EmitRtpToGstreamer(rec_data.data(), rec_len,
                                       (vhdr.block_id - 1) * FEC_K + m + 1, true, rssi, snr);
                }
            } else {
                const uint8_t inv_c = gf256_inv(gf256_pow2(m));
                uint16_t s1_len = blk->orig_len[FEC_K + 1];
                std::array<uint8_t, MAX_RTP_MTU> s1{};
                std::memcpy(s1.data(), blk->data[FEC_K + 1], blk->buf_len[FEC_K + 1]);

                for (uint8_t i = 0; i < FEC_K; ++i) {
                    if (i == m) continue;
                    const uint8_t ci = gf256_pow2(i);
                    s1_len ^= gf256_mul16(blk->orig_len[i], ci);
                    for (uint16_t b = 0; b < blk->buf_len[i]; ++b) {
                        s1[b] ^= gf256_mul(blk->data[i][b], ci);
                    }
                }
                const uint16_t rec_len = gf256_mul16(s1_len, inv_c);
                if (rec_len > 0 && rec_len <= MAX_RTP_MTU) {
                    std::array<uint8_t, MAX_RTP_MTU> rec_data{};
                    for (uint16_t b = 0; b < rec_len; ++b) {
                        rec_data[b] = gf256_mul(s1[b], inv_c);
                    }
                    blk->present[m]  = true;
                    blk->emitted[m]  = true;
                    blk->orig_len[m] = rec_len;
                    blk->buf_len[m]  = rec_len;
                    std::memcpy(blk->data[m], rec_data.data(), rec_len);
                    EmitRtpToGstreamer(rec_data.data(), rec_len,
                                       (vhdr.block_id - 1) * FEC_K + m + 1, true, rssi, snr);
                }
            }
            return;
        }

        // 3. Cas B : 2 paquets manquants (résolution avec P0 et P1 dans GF(2^8))
        if (missing_cnt == 2 && has_p0 && has_p1) {
            const uint8_t m1 = static_cast<uint8_t>(miss[0]);
            const uint8_t m2 = static_cast<uint8_t>(miss[1]);

            uint16_t s0_len = blk->orig_len[FEC_K];
            uint16_t s1_len = blk->orig_len[FEC_K + 1];
            const uint16_t max_b = std::max(blk->buf_len[FEC_K], blk->buf_len[FEC_K + 1]);

            std::array<uint8_t, MAX_RTP_MTU> s0{};
            std::array<uint8_t, MAX_RTP_MTU> s1{};
            std::memcpy(s0.data(), blk->data[FEC_K], blk->buf_len[FEC_K]);
            std::memcpy(s1.data(), blk->data[FEC_K + 1], blk->buf_len[FEC_K + 1]);

            for (uint8_t i = 0; i < FEC_K; ++i) {
                if (i == m1 || i == m2) continue;
                const uint8_t ci = gf256_pow2(i);
                s0_len ^= blk->orig_len[i];
                s1_len ^= gf256_mul16(blk->orig_len[i], ci);
                for (uint16_t b = 0; b < blk->buf_len[i]; ++b) {
                    s0[b] ^= blk->data[i][b];
                    s1[b] ^= gf256_mul(blk->data[i][b], ci);
                }
            }

            const uint8_t c1 = gf256_pow2(m1);
            const uint8_t c2 = gf256_pow2(m2);
            const uint8_t inv_dc = gf256_inv(c1 ^ c2);

            const uint16_t len2 = gf256_mul16(gf256_mul16(s0_len, c1) ^ s1_len, inv_dc);
            const uint16_t len1 = s0_len ^ len2;

            if (len1 > 0 && len1 <= MAX_RTP_MTU && len2 > 0 && len2 <= MAX_RTP_MTU) {
                std::array<uint8_t, MAX_RTP_MTU> d1{};
                std::array<uint8_t, MAX_RTP_MTU> d2{};
                for (uint16_t b = 0; b < max_b; ++b) {
                    d2[b] = gf256_mul(gf256_mul(s0[b], c1) ^ s1[b], inv_dc);
                    d1[b] = s0[b] ^ d2[b];
                }

                if (!blk->emitted[m1]) {
                    blk->present[m1]  = true;
                    blk->emitted[m1]  = true;
                    blk->orig_len[m1] = len1;
                    blk->buf_len[m1]  = len1;
                    std::memcpy(blk->data[m1], d1.data(), len1);
                    EmitRtpToGstreamer(d1.data(), len1,
                                       (vhdr.block_id - 1) * FEC_K + m1 + 1, true, rssi, snr);
                }
                if (!blk->emitted[m2]) {
                    blk->present[m2]  = true;
                    blk->emitted[m2]  = true;
                    blk->orig_len[m2] = len2;
                    blk->buf_len[m2]  = len2;
                    std::memcpy(blk->data[m2], d2.data(), len2);
                    EmitRtpToGstreamer(d2.data(), len2,
                                       (vhdr.block_id - 1) * FEC_K + m2 + 1, true, rssi, snr);
                }
            }
        }
    }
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
            if (vhdr.air_len > 0 &&
                mpdu_len >= MAC_HDR_LEN + sizeof(VideoChunkHeader) + vhdr.air_len) {
                const uint8_t *rtp_ptr = body + sizeof(VideoChunkHeader);
                ProcessFecVideoChunk(vhdr, rtp_ptr, pkt.RxAtrib.rssi[0], pkt.RxAtrib.snr[0]);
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
            if (!was_locked) {
                filtered_err_us = 0;
                _tsfl_phase_err_us.store(0, std::memory_order_release);
            }
        } else if (!is_band_transition_slot) {
            const uint32_t dt_tsfl_u32 = hw_tsfl - _ref_tsfl.load(std::memory_order_acquire);
            const uint64_t d_slots     = rx_abs_slot - _ref_abs_slot.load(std::memory_order_acquire);
            const int64_t  expected_dt = static_cast<int64_t>(d_slots) * slot_us;

            raw_err_us = static_cast<int64_t>(dt_tsfl_u32) - expected_dt;

            if (raw_err_us > -2500 && raw_err_us < 2500) {
                filtered_err_us = (3 * filtered_err_us + raw_err_us) / 4;
                if (filtered_err_us > 800) filtered_err_us = 800;
                if (filtered_err_us < -800) filtered_err_us = -800;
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
    std::array<FecRxBlock, 8> _fec_blocks{};
    size_t _fec_ring_cursor = 0;
    std::atomic<uint64_t> _udp_in_pkts{0};
    std::atomic<uint64_t> _udp_drop_pkts{0};
    std::atomic<uint64_t> _rx_vid_pkts{0};
    std::atomic<uint64_t> _rx_fec_rec_pkts{0};
    std::atomic<uint64_t> _rx_lost_pkts{0};
    std::atomic<uint64_t> _rx_win_pkts{0};
    std::atomic<uint64_t> _rx_win_lost{0};
    std::atomic<uint64_t> _rx_win_bytes{0};
    std::atomic<uint64_t> _rx_win_start_us{0};
    std::atomic<uint32_t> _last_vid_seq{0};
    std::atomic<bool>     _stop{false};
    std::atomic<bool>     _locked{false};
    std::atomic<bool>     _waiting_band_entry{false};
    std::atomic<bool>     _tsfl_ref_valid{false};
    std::atomic<uint32_t> _ref_tsfl{0};
    std::atomic<uint64_t> _ref_abs_slot{0};
    std::atomic<int64_t>  _tsfl_phase_err_us{0};
    std::atomic<int64_t>  _slot_duration_us{20000};
    std::atomic<uint64_t> _anchor_abs_slot{0};
    std::atomic<int64_t>  _anchor_time_us{0};
    std::atomic<int64_t>  _last_real_hb_us{0};
};
static Jaguar1FhssFpvFecTransceiver *g_xcvr = nullptr;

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
        std::fprintf(stderr, "Usage: %s <tx|rx> [port_udp] [fichier_trace.jsonl]\n", argv[0]);
        return 1;
    }

    const bool is_tx = (std::strcmp(argv[1], "tx") == 0);
    const uint16_t udp_port = (argc >= 3) ? static_cast<uint16_t>(std::atoi(argv[2])) : (is_tx ? 5000 : 5001);
    const char *json_path = (argc >= 4) ? argv[3] : (is_tx ? "trace_tx.jsonl" : "trace_rx.jsonl");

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
    cfg.tuning.txpwr_by_rate       = true;
    cfg.tuning.regulation          = devourer::Regulation::ETSI;
    cfg.tuning.teardown_power_down = true;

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
    Jaguar1FhssFpvFecTransceiver xcvr(*radio, json_log, SECRET_K0, SECRET_K1);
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

    std::printf("[INFO] Mode %s actif (0b05:17d2, UDP %u, FEC GF256 8+2) -> traces JSON dans '%s'\n",
                is_tx ? "TX" : "RX", udp_port, json_path);

    if (is_tx) {
        xcvr.RunTx(std::chrono::milliseconds(20), udp_port);
    } else {
        xcvr.RunRx(std::chrono::milliseconds(20), udp_port);
    }

    g_devourer_should_stop = true;
    if (usb_thread.joinable()) usb_thread.join();
    radio->Stop();
    session.close();
    return 0;
}

