/*
g++ -std=c++20 -O3 -march=native fhss_node.cpp -I../devourer/src ../devourer/build/libdevourer.a $(pkg-config --cflags --libs libusb-1.0) -lpthread -o fhss_node

./fhss_node rx 5600 1>/dev/null

gst-launch-1.0 udpsrc port=5600 caps="application/x-rtp,media=video,clock-rate=90000,encoding-name=H265,payload=96" ! \
  rtpjitterbuffer latency=350 drop-on-latency=true ! rtph265depay ! h265parse ! avdec_h265 ! autovideosink sync=false

./fhss_node tx 5600 1>/dev/null

gst-launch-1.0 videotestsrc is-live=true ! video/x-raw,format=I420,width=1280,height=720,framerate=30/1 ! \
  x265enc tune=zerolatency speed-preset=superfast bitrate=1400 key-int-max=60 \
  option-string="open-gop=0:scenecut=0:bframes=0:repeat-headers=1:vbv-maxrate=1400:vbv-bufsize=350:slices=8:intra-refresh=1" ! \
  rtph265pay config-interval=1 mtu=1200 ! udpsink host=127.0.0.1 port=5600 sync=false async=false


FEC Reed-Solomon GF(2⁸) (6/12)
FHSS sur les 38 canaux 20 MHz 2,4 GHz + 5 GHz, STBC + SGI, Heartbeat et statistiques de réparation
*/
/*
g++ -std=c++20 -O3 -march=native fhss_node.cpp -I../devourer/src ../devourer/build/libdevourer.a $(pkg-config --cflags --libs libusb-1.0) -lpthread -o fhss_node
*/

#include <iostream>
#include <iomanip>
#include <vector>
#include <array>
#include <map>
#include <cstring>
#include <csignal>
#include <atomic>
#include <mutex>
#include <thread>
#include <chrono>
#include <algorithm>
#include <cstdio>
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

inline int64_t now_us() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

// ==================== TRACEUR DE PERFORMANCE ASYNCHRONE (CSV) ====================
struct TraceEvent {
    int64_t  ts_us;        // Timestamp monotone (µs)
    uint8_t  ev_type;      // 1=RETUNE, 2=FEC_BLK, 3=STAT_1S
    uint8_t  channel;      // Canal 20 MHz actif
    uint16_t metric1;      // RETUNE: durée (µs / 10) | FEC: réparés | STAT: perte_radio (x10)
    uint16_t metric2;      // RETUNE: slot_id % 65535 | FEC: délai bloc (ms) | STAT: perdus
    int16_t  rssi_a;       // RSSI antenne A
    int16_t  rssi_b;       // RSSI antenne B
    int32_t  sync_err_us;  // Écart de phase TX/RX (µs)
};

class AsyncTracer {
    static constexpr size_t CAP = 8192;
    TraceEvent ring[CAP]{};
    std::atomic<size_t> head{0};
    std::atomic<size_t> tail{0};
    std::FILE* fp = nullptr;
    std::thread writer;
    std::atomic<bool>& run_flag;

public:
    AsyncTracer(const char* filename, std::atomic<bool>& rf) : run_flag(rf) {
        fp = std::fopen(filename, "w");
        if (fp) {
            std::fprintf(fp, "ts_us,event,channel,metric1,metric2,rssi_a,rssi_b,sync_err_us\n");
            writer = std::thread([this]() {
                while (run_flag.load() || tail.load() != head.load()) {
                    size_t t = tail.load(std::memory_order_relaxed);
                    size_t h = head.load(std::memory_order_acquire);
                    if (t == h) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(50));
                        continue;
                    }
                    while (t != h) {
                        const auto& e = ring[t % CAP];
                        const char* name = (e.ev_type == 1) ? "RETUNE" :
                                           (e.ev_type == 2) ? "FEC_BLK" : "STAT_1S";
                        std::fprintf(fp, "%ld,%s,%u,%u,%u,%d,%d,%d\n",
                                     e.ts_us, name, e.channel, e.metric1, e.metric2,
                                     e.rssi_a, e.rssi_b, e.sync_err_us);
                        ++t;
                    }
                    tail.store(t, std::memory_order_release);
                    std::fflush(fp);
                }
            });
        }
    }

    void push(const TraceEvent& ev) {
        size_t h = head.load(std::memory_order_relaxed);
        if (h - tail.load(std::memory_order_acquire) < CAP) {
            ring[h % CAP] = ev;
            head.store(h + 1, std::memory_order_release);
        }
    }

    ~AsyncTracer() {
        if (writer.joinable()) writer.join();
        if (fp) std::fclose(fp);
    }
};
// ==================== MOTEUR FEC REED-SOLOMON GF(2^8) (K=6, N=12) ====================
namespace fec {
constexpr int K = 6;
constexpr int N = 12;
constexpr size_t MAX_SHARD = 1450;

struct GF256 {
    uint8_t exp[512]{};
    uint8_t log[256]{};
    uint8_t parity_matrix[N - K][K]{};

    constexpr GF256() {
        uint16_t x = 1;
        for (int i = 0; i < 255; ++i) {
            exp[i] = static_cast<uint8_t>(x);
            exp[i + 255] = static_cast<uint8_t>(x);
            log[x] = static_cast<uint8_t>(i);
            x <<= 1;
            if (x & 0x100) x ^= 0x11d;
        }
        log[0] = 0;
        for (int r = 0; r < (N - K); ++r) {
            for (int c = 0; c < K; ++c) {
                uint8_t denom = static_cast<uint8_t>((K + r) ^ c);
                parity_matrix[r][c] = exp[255 - log[denom]];
            }
        }
    }

    constexpr uint8_t mul(uint8_t a, uint8_t b) const {
        return (a == 0 || b == 0) ? 0 : exp[log[a] + log[b]];
    }

    constexpr uint8_t inv(uint8_t a) const {
        return exp[255 - log[a]];
    }
};

constexpr GF256 gf{};

inline void mul_acc(uint8_t* __restrict dst, const uint8_t* __restrict src, uint8_t coeff, size_t len) {
    if (coeff == 0) return;
    if (coeff == 1) {
        for (size_t i = 0; i < len; ++i) dst[i] ^= src[i];
        return;
    }
    const uint8_t log_c = gf.log[coeff];
    for (size_t i = 0; i < len; ++i) {
        uint8_t s = src[i];
        dst[i] ^= (s != 0) ? gf.exp[gf.log[s] + log_c] : 0;
    }
}

inline bool decode_block(uint8_t shards[N][MAX_SHARD], const bool present[N], size_t shard_len) {
    int idx[K];
    int count = 0;
    for (int i = 0; i < N && count < K; ++i) {
        if (present[i]) idx[count++] = i;
    }
    if (count < K) return false;

    bool all_data_ok = true;
    for (int i = 0; i < K; ++i) {
        if (!present[i]) { all_data_ok = false; break; }
    }
    if (all_data_ok) return true;

    uint8_t mat[K][K]{};
    uint8_t inv_mat[K][K]{};
    for (int r = 0; r < K; ++r) {
        inv_mat[r][r] = 1;
        int s = idx[r];
        if (s < K) {
            mat[r][s] = 1;
        } else {
            for (int c = 0; c < K; ++c) mat[r][c] = gf.parity_matrix[s - K][c];
        }
    }

    for (int col = 0; col < K; ++col) {
        int pivot = col;
        while (pivot < K && mat[pivot][col] == 0) ++pivot;
        if (pivot == K) return false;
        if (pivot != col) {
            for (int c = 0; c < K; ++c) {
                std::swap(mat[col][c], mat[pivot][c]);
                std::swap(inv_mat[col][c], inv_mat[pivot][c]);
            }
        }
        uint8_t scale = gf.inv(mat[col][col]);
        for (int c = 0; c < K; ++c) {
            mat[col][c] = gf.mul(mat[col][c], scale);
            inv_mat[col][c] = gf.mul(inv_mat[col][c], scale);
        }
        for (int r = 0; r < K; ++r) {
            if (r == col || mat[r][col] == 0) continue;
            uint8_t factor = mat[r][col];
            for (int c = 0; c < K; ++c) {
                mat[r][c] ^= gf.mul(factor, mat[col][c]);
                inv_mat[r][c] ^= gf.mul(factor, inv_mat[col][c]);
            }
        }
    }

    for (int d = 0; d < K; ++d) {
        if (present[d]) continue;
        std::memset(shards[d], 0, shard_len);
        for (int r = 0; r < K; ++r) {
            mul_acc(shards[d], shards[idx[r]], inv_mat[d][r], shard_len);
        }
    }
    return true;
}
} // namespace fec
enum PacketType : uint8_t {
    PKT_HEARTBEAT = 0x01,
    PKT_VIDEO_FEC = 0x03
};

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
    uint8_t  frag_idx      = 0;
    uint32_t slot_id       = 0;
    uint16_t offset_ms     = 0;
    uint16_t global_seq    = 0;
    uint32_t block_id      = 0;
};

inline bool is_band_transition_guard(size_t table_idx) {
    return (table_idx >= 25 && table_idx <= 31) || (table_idx >= 45 && table_idx <= 51);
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
    int sock_buf_sz = 1024 * 1024;
    setsockopt(sock, SOL_SOCKET, SO_RCVBUF, &sock_buf_sz, sizeof(sock_buf_sz));
    setsockopt(sock, SOL_SOCKET, SO_SNDBUF, &sock_buf_sz, sizeof(sock_buf_sz));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(udp_port);

    {
        AsyncTracer tracer((mode == "tx") ? "trace_tx.csv" : "trace_rx.csv", running);

        Logger_t logger = std::make_shared<Logger>();
        logger->set_level(Logger::Level::Warn);
        WiFiDriver driver(logger);
        auto radio = driver.CreateRadio(handle);
        g_radio = radio.get();

        // 38 canaux 20 MHz (25 en 5 GHz + 13 en 2.4 GHz) avec garde inter-bande de 320 ms
        const std::vector<uint8_t> hop_table = {
            36, 149, 100, 52, 165, 116, 40, 132, 153, 56, 104, 157, 44,
            120, 136, 60, 161, 108, 48, 124, 140, 64, 112, 128, 144,
            1, 1, 1, 1, 1, 1, 1, 1,
            7, 13, 4, 10, 2, 8, 5, 11, 3, 9, 12, 6,
            36, 36, 36, 36, 36, 36, 36, 36
        };
        constexpr int64_t SLOT_US = 40000;
        if (mode == "tx") {
            // ==================== PC 1 : ÉMETTEUR + TRACE TX ====================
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
                uint64_t prev_sub = 0, prev_fail = 0;
                while (running) {
                    auto ts = radio->GetTxStats();
                    uint8_t ch = current_ch.load();
                    uint64_t d_sub = ts.submitted - prev_sub;
                    uint64_t d_fail = ts.failed - prev_fail;
                    prev_sub = ts.submitted;
                    prev_fail = ts.failed;

                    tracer.push(TraceEvent{
                        now_us(), 3, ch,
                        static_cast<uint16_t>(std::min<uint64_t>(d_sub, 65535)),
                        static_cast<uint16_t>(std::min<uint64_t>(d_fail, 65535)),
                        0, 0, 0
                    });

                    std::cerr << "\r[TX Trace] "
                              << (ch <= 14 ? "2.4G" : "5G  ")
                              << " CH:" << std::setw(3) << static_cast<int>(ch)
                              << " | Débit:" << std::setw(4) << d_sub << " pkt/s"
                              << " | Échecs:" << std::setw(4) << ts.failed << "   " << std::flush;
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
                            int64_t sw0 = now_us();
                            radio->FastRetune(next_ch, true);
                            int64_t sw_us = now_us() - sw0;
                            tracer.push(TraceEvent{
                                sw0, 1, next_ch,
                                static_cast<uint16_t>(std::min<int64_t>(sw_us / 10, 65535)),
                                static_cast<uint16_t>(slot % 65535), 0, 0, 0
                            });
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

            alignas(64) uint8_t fec_block[fec::N][fec::MAX_SHARD]{};
            alignas(64) uint8_t tx_single_buf[2048]{};
            alignas(64) uint8_t tx_parity_bufs[fec::N - fec::K][2048]{};

            size_t   block_max_len = 0;
            int      frag_count = 0;
            uint32_t block_id = 0;
            int64_t  block_start_us = now_us();

            auto fill_header = [&](uint8_t* dst, uint8_t type, uint8_t f_idx, uint32_t b_id) {
                int64_t t = now_us();
                uint32_t slot = static_cast<uint32_t>((t - t0_us) / SLOT_US);
                int64_t off_ms = std::max<int64_t>(0, (t - (t0_us + slot * SLOT_US)) / 1000);

                FhssHeader hdr;
                hdr.pkt_type   = type;
                hdr.frag_idx   = f_idx;
                hdr.slot_id    = slot;
                hdr.offset_ms  = static_cast<uint16_t>(off_ms);
                hdr.global_seq = seq_counter.fetch_add(1);
                hdr.block_id   = b_id;
                std::memcpy(dst, &hdr, sizeof(FhssHeader));
            };

            auto flush_fec_parity = [&]() {
                if (frag_count == 0) return;
                while (frag_count < fec::K) {
                    std::memset(fec_block[frag_count], 0, block_max_len);
                    ++frag_count;
                }

                TxPacketView views[fec::N - fec::K];
                const size_t pkt_len = sizeof(FhssHeader) + block_max_len;

                for (int p = 0; p < (fec::N - fec::K); ++p) {
                    std::memset(fec_block[fec::K + p], 0, block_max_len);
                    for (int d = 0; d < fec::K; ++d) {
                        fec::mul_acc(fec_block[fec::K + p], fec_block[d], fec::gf.parity_matrix[p][d], block_max_len);
                    }
                    fill_header(tx_parity_bufs[p], PKT_VIDEO_FEC, static_cast<uint8_t>(fec::K + p), block_id);
                    std::memcpy(tx_parity_bufs[p] + sizeof(FhssHeader), fec_block[fec::K + p], block_max_len);
                    views[p] = TxPacketView{tx_parity_bufs[p], pkt_len};
                }

                {
                    std::lock_guard<std::mutex> lock(usb_mutex);
                    radio->send_packets(views, fec::N - fec::K);
                }

                ++block_id;
                frag_count = 0;
                block_max_len = 0;
            };

            alignas(64) uint8_t rtp_in[1500];
            while (running) {
                uint32_t slot = static_cast<uint32_t>((now_us() - t0_us) / SLOT_US);
                size_t idx = slot % hop_table.size();

                if (is_band_transition_guard(idx)) {
                    if (frag_count > 0) flush_fec_parity();
                    while (recv(sock, rtp_in, sizeof(rtp_in), MSG_DONTWAIT) > 0) {}
                    std::this_thread::sleep_for(std::chrono::milliseconds(2));
                    continue;
                }

                ssize_t rtp_len = recv(sock, rtp_in, sizeof(rtp_in), 0);
                if (!running) break;

                if (rtp_len > 0 && static_cast<size_t>(rtp_len + 2) <= fec::MAX_SHARD) {
                    if (frag_count == 0) block_start_us = now_us();

                    uint16_t u16_len = static_cast<uint16_t>(rtp_len);
                    size_t shard_sz = static_cast<size_t>(rtp_len) + 2;
                    std::memset(fec_block[frag_count], 0, fec::MAX_SHARD);
                    std::memcpy(fec_block[frag_count], &u16_len, 2);
                    std::memcpy(fec_block[frag_count] + 2, rtp_in, rtp_len);
                    block_max_len = std::max(block_max_len, shard_sz);

                    fill_header(tx_single_buf, PKT_VIDEO_FEC, static_cast<uint8_t>(frag_count), block_id);
                    std::memcpy(tx_single_buf + sizeof(FhssHeader), fec_block[frag_count], shard_sz);
                    {
                        std::lock_guard<std::mutex> lock(usb_mutex);
                        radio->send_packet(tx_single_buf, sizeof(FhssHeader) + shard_sz);
                    }

                    ++frag_count;
                    if (frag_count == fec::K) {
                        flush_fec_parity();
                    }
                } else {
                    if (frag_count > 0 && (now_us() - block_start_us) > 12000) {
                        flush_fec_parity();
                    } else {
                        fill_header(tx_single_buf, PKT_HEARTBEAT, 0, block_id);
                        std::lock_guard<std::mutex> lock(usb_mutex);
                        radio->send_packet(tx_single_buf, sizeof(FhssHeader));
                    }
                }
            }
            hopper.join();
            tx_stats_printer.join();
            usb_pump.join();
        } else if (mode == "rx") {
            // ==================== PC 2 : RÉCEPTEUR + TRACE RX ====================
            inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);

            std::atomic<bool> rx_ready{false};
            std::atomic<bool> locked{false};
            std::atomic<uint8_t> current_ch{hop_table[0]};
            std::atomic<int64_t> last_rx_us{0};
            std::atomic<int64_t> est_tx_t0_us{0};

            std::atomic<uint64_t> stats_rx_pkts{0};
            std::atomic<uint64_t> stats_lost_pkts{0};
            std::atomic<uint64_t> stats_fec_repaired{0};
            std::atomic<uint64_t> stats_fec_unrecoverable{0};
            std::atomic<uint64_t> stats_video_bytes{0};
            std::atomic<uint64_t> stats_rssi_a_sum{0};
            std::atomic<uint64_t> stats_rssi_b_sum{0};
            std::atomic<uint64_t> stats_phy_cnt{0};

            bool has_last_seq = false;
            uint16_t last_seq = 0;

            struct RxFecBlock {
                alignas(64) uint8_t shards[fec::N][fec::MAX_SHARD]{};
                bool     present[fec::N]{};
                bool     delivered[fec::K]{};
                int      count = 0;
                size_t   max_len = 0;
                bool     completed = false;
                int64_t  first_seen_us = 0;
            };
            std::map<uint32_t, RxFecBlock> rx_blocks;
            uint32_t last_retired_block = 0;
            bool has_retired_block = false;

            auto deliver_shard = [&](RxFecBlock& blk, int d) {
                if (blk.delivered[d]) return;
                blk.delivered[d] = true;
                uint16_t orig_len = 0;
                std::memcpy(&orig_len, blk.shards[d], 2);
                if (orig_len > 0 && orig_len <= 1450) {
                    stats_video_bytes.fetch_add(orig_len);
                    sendto(sock, blk.shards[d] + 2, orig_len, 0, (sockaddr*)&addr, sizeof(addr));
                }
            };

            auto on_packet = [&](const Packet& pkt) {
                rx_ready.store(true);
                if (pkt.RxAtrib.pkt_rpt_type != RX_PACKET_TYPE::NORMAL_RX)
                    return;

                const size_t fcs_len = pkt.RxAtrib.fcs_present ? 4 : 0;
                const size_t rx_hdr_len = 24 + 16;

                if (pkt.Data.size() >= rx_hdr_len + fcs_len && !pkt.RxAtrib.crc_err) {
                    uint16_t magic = 0;
                    std::memcpy(&magic, pkt.Data.data() + 24, sizeof(uint16_t));
                    if (magic == 0x4648) {
                        uint8_t  pkt_type  = pkt.Data[26];
                        uint8_t  frag_idx  = pkt.Data[27];
                        uint32_t tx_slot   = 0;
                        uint16_t tx_off_ms = 0;
                        uint16_t seq       = 0;
                        uint32_t block_id  = 0;

                        std::memcpy(&tx_slot,   pkt.Data.data() + 28, sizeof(uint32_t));
                        std::memcpy(&tx_off_ms, pkt.Data.data() + 32, sizeof(uint16_t));
                        std::memcpy(&seq,       pkt.Data.data() + 34, sizeof(uint16_t));
                        std::memcpy(&block_id,  pkt.Data.data() + 36, sizeof(uint32_t));

                        if (has_last_seq) {
                            uint16_t delta = static_cast<uint16_t>(seq - last_seq);
                            if (delta > 1 && delta < 3000) {
                                stats_lost_pkts.fetch_add(delta - 1);
                            }
                        }
                        last_seq = seq;
                        has_last_seq = true;
                        stats_rx_pkts.fetch_add(1);

                        int16_t ra = 0, rb = 0;
                        if (pkt.RxAtrib.physt) {
                            ra = pkt.RxAtrib.rssi[0];
                            rb = pkt.RxAtrib.rssi[1];
                            stats_rssi_a_sum.fetch_add(ra);
                            stats_rssi_b_sum.fetch_add(rb);
                            stats_phy_cnt.fetch_add(1);
                        }

                        int64_t t = now_us();
                        int64_t sample_t0 = t - (static_cast<int64_t>(tx_slot) * SLOT_US +
                                                 static_cast<int64_t>(tx_off_ms) * 1000);
                        int32_t sync_err = 0;
                        if (!locked.load()) {
                            est_tx_t0_us.store(sample_t0);
                        } else if (!is_band_transition_guard(tx_slot % hop_table.size())) {
                            int64_t cur_t0 = est_tx_t0_us.load();
                            sync_err = static_cast<int32_t>(sample_t0 - cur_t0);
                            est_tx_t0_us.store(cur_t0 + (sample_t0 - cur_t0) / 8);
                        }
                        last_rx_us.store(t);
                        locked.store(true);

                        size_t valid_len = pkt.Data.size() - fcs_len;
                        if (pkt_type == PKT_VIDEO_FEC && valid_len > rx_hdr_len && frag_idx < fec::N) {
                            if (has_retired_block && static_cast<int32_t>(block_id - last_retired_block) <= 0)
                                return;

                            size_t payload_len = std::min(valid_len - rx_hdr_len, fec::MAX_SHARD);
                            auto& blk = rx_blocks[block_id];
                            if (blk.count == 0) blk.first_seen_us = t;

                            if (!blk.present[frag_idx]) {
                                std::memset(blk.shards[frag_idx], 0, fec::MAX_SHARD);
                                std::memcpy(blk.shards[frag_idx], pkt.Data.data() + rx_hdr_len, payload_len);
                                blk.present[frag_idx] = true;
                                blk.count++;
                                blk.max_len = std::max(blk.max_len, payload_len);

                                if (frag_idx < fec::K) {
                                    deliver_shard(blk, frag_idx);
                                }

                                if (!blk.completed && blk.count >= fec::K) {
                                    int missing_before = 0;
                                    for (int d = 0; d < fec::K; ++d) {
                                        if (!blk.present[d]) ++missing_before;
                                    }
                                    if (missing_before > 0) {
                                        if (fec::decode_block(blk.shards, blk.present, blk.max_len)) {
                                            stats_fec_repaired.fetch_add(missing_before);
                                            for (int d = 0; d < fec::K; ++d) {
                                                deliver_shard(blk, d);
                                            }
                                        }
                                    }
                                    blk.completed = true;
                                    uint16_t blk_delay_ms = static_cast<uint16_t>((t - blk.first_seen_us) / 1000);
                                    tracer.push(TraceEvent{
                                        t, 2, current_ch.load(),
                                        static_cast<uint16_t>(missing_before), blk_delay_ms,
                                        ra, rb, sync_err
                                    });
                                }
                            }

                            while (!rx_blocks.empty()) {
                                auto it = rx_blocks.begin();
                                if ((t - it->second.first_seen_us) > 100000 || rx_blocks.size() > 24) {
                                    if (!it->second.completed) {
                                        for (int d = 0; d < fec::K; ++d) {
                                            if (!it->second.delivered[d]) stats_fec_unrecoverable.fetch_add(1);
                                        }
                                    }
                                    last_retired_block = it->first;
                                    has_retired_block = true;
                                    rx_blocks.erase(it);
                                } else {
                                    break;
                                }
                            }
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
                        if ((t - last_rx_us.load()) > 1200000) {
                            locked.store(false);
                            has_last_seq = false;
                            if (active_ch != hop_table[0]) {
                                int64_t sw0 = now_us();
                                radio->FastRetune(hop_table[0], true);
                                int64_t sw_us = now_us() - sw0;
                                tracer.push(TraceEvent{
                                    sw0, 1, hop_table[0],
                                    static_cast<uint16_t>(std::min<int64_t>(sw_us / 10, 65535)),
                                    0, 0, 0, 0
                                });
                                active_ch = hop_table[0];
                                current_ch.store(active_ch);
                            }
                        } else {
                            int64_t elapsed = std::max<int64_t>(0, t - est_tx_t0_us.load());
                            uint32_t target_slot = static_cast<uint32_t>(elapsed / SLOT_US);
                            uint8_t target_ch = hop_table[target_slot % hop_table.size()];

                            if (target_ch != active_ch) {
                                int64_t sw0 = now_us();
                                radio->FastRetune(target_ch, true);
                                int64_t sw_us = now_us() - sw0;
                                tracer.push(TraceEvent{
                                    sw0, 1, target_ch,
                                    static_cast<uint16_t>(std::min<int64_t>(sw_us / 10, 65535)),
                                    static_cast<uint16_t>(target_slot % 65535), 0, 0, 0
                                });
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
                    uint64_t rx       = stats_rx_pkts.exchange(0);
                    uint64_t lost     = stats_lost_pkts.exchange(0);
                    uint64_t repaired = stats_fec_repaired.exchange(0);
                    uint64_t unrec    = stats_fec_unrecoverable.exchange(0);
                    uint64_t bytes    = stats_video_bytes.exchange(0);
                    uint64_t rssi_a   = stats_rssi_a_sum.exchange(0);
                    uint64_t rssi_b   = stats_rssi_b_sum.exchange(0);
                    uint64_t phy_cnt  = stats_phy_cnt.exchange(0);

                    uint64_t total_radio = rx + lost;
                    double radio_loss_pct = (total_radio > 0) ? (100.0 * lost / total_radio) : (locked.load() ? 0.0 : 100.0);
                    int avg_a = (phy_cnt > 0) ? static_cast<int>(rssi_a / phy_cnt) : 0;
                    int avg_b = (phy_cnt > 0) ? static_cast<int>(rssi_b / phy_cnt) : 0;
                    double kbps = (bytes * 8.0) / 1000.0;
                    uint8_t ch = current_ch.load();

                    tracer.push(TraceEvent{
                        now_us(), 3, ch,
                        static_cast<uint16_t>(radio_loss_pct * 10),
                        static_cast<uint16_t>(std::min<uint64_t>(unrec, 65535)),
                        static_cast<int16_t>(avg_a),
                        static_cast<int16_t>(avg_b),
                        0
                    });

                    std::cerr << "\r[" << (locked.load() ? "LOCKED" : "SCAN  ") << "] "
                              << (ch <= 14 ? "2.4G" : "5G  ")
                              << " CH:" << std::setw(3) << static_cast<int>(ch) << " | "
                              << "Perte Radio:" << std::fixed << std::setprecision(1) << std::setw(5) << radio_loss_pct << "% | "
                              << "FEC Réparés:" << std::setw(3) << repaired << " | "
                              << "Perdus:" << std::setw(3) << unrec << " | "
                              << "RSSI:" << std::setw(2) << avg_a << "/" << std::setw(2) << avg_b << " | "
                              << "Vidéo:" << std::setprecision(0) << std::setw(4) << kbps << " kbps   "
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

