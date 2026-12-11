/*
g++ -std=c++20 -O3 -march=native fhss_mono_fec.cpp -I../devourer/src ../devourer/build/libdevourer.a $(pkg-config --cflags --libs libusb-1.0) -lpthread -o fhss_mono_fec

DEVOURER_LOG_TXPWR=1 ./fhss_mono_fec master 5 tx.jsonl MCS2/20/STBC/SGI -12
-12 à -24 (-3 à -6 dB) : idéal sur table si le LNA du récepteur sature
+8 à +16 (+2 à +4 dB)

./fhss_mono_fec master 5 tx.jsonl
./fhss_mono_fec slave 5 rx.jsonl

./fhss_mono_fec master 2.4 tx.jsonl
./fhss_mono_fec slave 2.4 rx.jsonl


gst-launch-1.0 \
  videotestsrc is-live=true pattern=ball ! \
  video/x-raw,format=I420,width=800,height=450,framerate=30/1 ! \
  x265enc tune=zerolatency speed-preset=ultrafast bitrate=900 key-int-max=15 \
    option-string="open-gop=0:scenecut=0:bframes=0:repeat-headers=1:vbv-maxrate=1000:vbv-bufsize=250" ! \
  rtph265pay config-interval=-1 mtu=800 ! \
  udpsink host=127.0.0.1 port=5000 sync=false async=false

gst-launch-1.0 \
  udpsrc port=5001 buffer-size=524288 \
    caps="application/x-rtp,media=video,encoding-name=H265,clock-rate=90000" ! \
  rtpjitterbuffer latency=120 drop-on-latency=true ! \
  rtph265depay ! \
  h265parse ! \
  avdec_h265 ! \
  videoconvert ! \
  autovideosink sync=true

*/

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <numeric>
#include <thread>
#include <vector>
#include <arpa/inet.h>
#include <libusb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#include "DeviceConfig.h"
#include "IRadio.h"
#include "RadiotapBuilder.h"
#include "RxPacket.h"
#include "SelectedChannel.h"
#include "TxMode.h"
#include "WiFiDriver.h"
#include "logger.h"

namespace {
constexpr uint32_t kMagic = 0x484F5031u;
constexpr uint32_t kStreamMagic = 0x53545231u;  // 'STR1'
constexpr size_t kMaxStreamPayload = 2048;
constexpr size_t kFecK = 4;
constexpr uint16_t kFecFlag = 0x8000u;
constexpr size_t kMaxTxQueue = 128;
constexpr size_t kMaxPacketsPerSlot = 8;
constexpr uint16_t kUdpRxPort = 5000;
constexpr uint16_t kUdpTxPort = 5001;
constexpr uint64_t kSeed = 0x0123456789abcdefULL, kSlotUs = 20000;
constexpr uint32_t kTxGuardUs = 2200;
constexpr uint32_t kTxStartDelayUs = 1100;
constexpr uint32_t kTxPaceUs = 350;
constexpr int64_t kSlaveHopLeadUs = 0;
constexpr const char *kDefaultTxMode = "MCS2/20/STBC/SGI";
constexpr double kMaxSkewPpm = 120.0;
std::atomic<bool> g_stop{false};

struct Marker {
  uint32_t magic, epoch;
  uint64_t slot;
  uint32_t phase, tag;
  uint64_t hb_seq;
};
static_assert(sizeof(Marker) == 32);

struct StreamHdr {
  uint64_t seq;
  uint32_t magic;
  uint16_t len;
  uint16_t reserved;
};
static_assert(sizeof(StreamHdr) == 16);

struct UdpSock {
  int fd = -1;
  sockaddr_in addr{};

  bool open_bind(uint16_t port) {
    fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return false;
    int reuse = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    std::memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port);
    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
      ::close(fd);
      fd = -1;
      return false;
    }
    timeval tv{0, 50000};  // 50ms timeout so shutdown is prompt
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    return true;
  }

  bool open_send(const char* ip, uint16_t port) {
    fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return false;
    std::memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (::inet_pton(AF_INET, ip, &addr.sin_addr) <= 0) {
      ::close(fd);
      fd = -1;
      return false;
    }
    return true;
  }

  void close_sock() {
    if (fd >= 0) {
      ::close(fd);
      fd = -1;
    }
  }
};

struct TraceRec {
  int64_t t_us;
  int64_t err_us;
  int64_t drift_us;
  double drift_ppm;
  uint64_t slot;
  uint64_t missed_slots;
  uint64_t missed_hb;
  uint64_t hb_seq;
  uint8_t ch, rssi, stbc, sgi;
};

struct TraceRing {
  static constexpr size_t N = 4096;
  TraceRec buf[N]{};
  std::atomic<size_t> w{0}, r{0};
  std::atomic<uint64_t> dropped{0};

  void push(const TraceRec &x) {
    const size_t wi = w.load(std::memory_order_relaxed);
    const size_t next = (wi + 1) % N;
    if (next == r.load(std::memory_order_acquire)) {
      dropped.fetch_add(1, std::memory_order_relaxed);
      return;
    }
    buf[wi] = x;
    w.store(next, std::memory_order_release);
  }

  void drain(FILE *f) {
    const uint64_t lost_now = dropped.exchange(0, std::memory_order_acq_rel);
    if (lost_now > 0) {
      std::fprintf(f, "{\"t_us\":%lld,\"ev\":\"drop\",\"ring_dropped\":%llu}\n",
                   (long long)now_us(), (unsigned long long)lost_now);
    }
    for (size_t ri = r.load(std::memory_order_relaxed);
         ri != w.load(std::memory_order_acquire); ri = (ri + 1) % N) {
      const auto &x = buf[ri];
      std::fprintf(
          f,
          "{\"t_us\":%lld,\"ev\":\"rx\",\"slot\":%llu,\"ch\":%u,\"err_us\":%lld,"
          "\"drift_us\":%lld,\"drift_ppm\":%.2f,\"missed_slots\":%llu,"
          "\"missed_hb\":%llu,\"hb_seq\":%llu,\"rssi\":%u,\"stbc\":%u,\"sgi\":%u}\n",
          (long long)x.t_us, (unsigned long long)x.slot, x.ch, (long long)x.err_us,
          (long long)x.drift_us, x.drift_ppm, (unsigned long long)x.missed_slots,
          (unsigned long long)x.missed_hb, (unsigned long long)x.hb_seq,
          x.rssi, x.stbc, x.sgi);
      r.store((ri + 1) % N, std::memory_order_release);
    }
  }

  static int64_t now_us() {
    using namespace std::chrono;
    return duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
  }
};

enum class PktEvKind : uint8_t { TX_STR = 1, RX_STR = 2 };

struct PktTraceRec {
  int64_t t_us;
  PktEvKind kind;
  uint64_t seq;
  uint64_t slot;
  uint16_t len;
  uint8_t ch;
  int8_t rssi;
  uint8_t stbc;
  uint8_t sgi;
};

struct PktTraceRing {
  static constexpr size_t N = 8192;
  PktTraceRec buf[N]{};
  std::atomic<size_t> w{0}, r{0};
  std::atomic<uint64_t> dropped{0};

  void push(const PktTraceRec &x) {
    const size_t wi = w.load(std::memory_order_relaxed);
    const size_t next = (wi + 1) % N;
    if (next == r.load(std::memory_order_acquire)) {
      dropped.fetch_add(1, std::memory_order_relaxed);
      return;
    }
    buf[wi] = x;
    w.store(next, std::memory_order_release);
  }

  void drain(FILE *f) {
    const uint64_t lost_now = dropped.exchange(0, std::memory_order_acq_rel);
    if (lost_now > 0) {
      std::fprintf(f, "{\"t_us\":%lld,\"ev\":\"pkt_drop\",\"ring_dropped\":%llu}\n",
                   (long long)TraceRing::now_us(), (unsigned long long)lost_now);
    }
    for (size_t ri = r.load(std::memory_order_relaxed);
         ri != w.load(std::memory_order_acquire); ri = (ri + 1) % N) {
      const auto &x = buf[ri];
      if (x.kind == PktEvKind::TX_STR) {
        std::fprintf(f,
                     "{\"t_us\":%lld,\"ev\":\"tx\",\"kind\":\"str\",\"seq\":%llu,"
                     "\"slot\":%llu,\"ch\":%u,\"len\":%u}\n",
                     (long long)x.t_us, (unsigned long long)x.seq,
                     (unsigned long long)x.slot, x.ch, x.len);
      } else {
        std::fprintf(f,
                     "{\"t_us\":%lld,\"ev\":\"rx\",\"kind\":\"str\",\"seq\":%llu,"
                     "\"slot\":%llu,\"ch\":%u,\"len\":%u,\"rssi\":%d,"
                     "\"stbc\":%u,\"sgi\":%u}\n",
                     (long long)x.t_us, (unsigned long long)x.seq,
                     (unsigned long long)x.slot, x.ch, x.len, int(x.rssi),
                     x.stbc, x.sgi);
      }
      r.store((ri + 1) % N, std::memory_order_release);
    }
  }
};

int64_t now_us() { return TraceRing::now_us(); }

uint64_t mix64(uint64_t x) {
  x ^= x >> 33; x *= 0xff51afd7ed558ccdULL;
  x ^= x >> 33; x *= 0xc4ceb9fe1a85ec53ULL;
  return x ^ (x >> 33);
}

uint32_t tag_of(const Marker &m) {
  return uint32_t(mix64(kSeed ^ m.slot ^ (uint64_t(m.epoch) << 32) ^
                       m.phase ^ m.hb_seq));
}

uint8_t slot_ch(uint64_t slot, const std::vector<uint8_t> &chs) {
  return chs[size_t(mix64(slot ^ kSeed) % chs.size())];
}

inline double skew_scale(double skew_ppm) {
  return 1.0 + (skew_ppm * 1e-6);
}

inline int64_t wall_to_sync_elapsed_us(int64_t dt_us, double skew_ppm) {
  return static_cast<int64_t>(std::llround(double(dt_us) * skew_scale(skew_ppm)));
}

inline uint32_t compute_phase(int64_t t_us, int64_t org_us, uint64_t slot,
                              bool master, double skew_ppm) {
  const int64_t dt = std::max<int64_t>(0, t_us - org_us);
  const int64_t sync_dt = master ? dt : wall_to_sync_elapsed_us(dt, skew_ppm);
  return uint32_t(std::clamp<int64_t>(
      sync_dt - int64_t(slot * kSlotUs), 0, int64_t(kSlotUs - 1)));
}

void send_beacon(IRadio *r, std::mutex &rmtx, const uint8_t ta[6],
                 uint32_t epoch, uint64_t slot, uint32_t phase, uint64_t hb_seq) {
  static constexpr uint8_t kRtap[] = {0, 0, 10, 0, 0, 0x80, 0, 0, 0x08, 0};
  uint8_t hdr[24] = {0x40, 0, 0, 0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
  std::memcpy(hdr + 10, ta, 6);
  std::memcpy(hdr + 16, ta, 6);
  Marker m{kMagic, epoch, slot, phase, 0, hb_seq};
  m.tag = tag_of(m);
  std::vector<uint8_t> f(kRtap, kRtap + sizeof(kRtap));
  f.insert(f.end(), hdr, hdr + 24);
  auto *p = reinterpret_cast<const uint8_t *>(&m);
  f.insert(f.end(), p, p + sizeof(m));
  std::lock_guard<std::mutex> lk(rmtx);
  if (r && !g_stop.load(std::memory_order_acquire)) r->send_packet(f.data(), f.size());
}

void send_stream_frame(IRadio *r, std::mutex &rmtx, const uint8_t ta[6],
                       uint64_t seq, const uint8_t *payload, uint16_t len, uint16_t flags = 0) {
  if (!payload || len == 0 || len > kMaxStreamPayload) return;
  // Match beacon frame header (0x40) so RX filters that pass beacons also pass stream frames
  static constexpr uint8_t kRtap[] = {0, 0, 10, 0, 0, 0x80, 0, 0, 0x08, 0};
  uint8_t hdr[24] = {0x40, 0, 0, 0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
  std::memcpy(hdr + 10, ta, 6);
  std::memcpy(hdr + 16, ta, 6);

  StreamHdr sh{seq, kStreamMagic, len, flags};
  std::vector<uint8_t> f;
  f.reserve(sizeof(kRtap) + sizeof(hdr) + sizeof(sh) + len);
  f.insert(f.end(), kRtap, kRtap + sizeof(kRtap));
  f.insert(f.end(), hdr, hdr + sizeof(hdr));
  auto *sp = reinterpret_cast<const uint8_t *>(&sh);
  f.insert(f.end(), sp, sp + sizeof(sh));
  f.insert(f.end(), payload, payload + len);

  std::lock_guard<std::mutex> lk(rmtx);
  if (r && !g_stop.load(std::memory_order_acquire)) r->send_packet(f.data(), f.size());
}
}  // namespace

int main(int argc, char **argv) {
  std::signal(SIGINT, [](int) { g_stop = true; });
  std::signal(SIGTERM, [](int) { g_stop = true; });
  const bool master = argc > 1 && std::strcmp(argv[1], "master") == 0;
  const bool band24 = argc > 2 && std::strcmp(argv[2], "2.4") == 0;
  if (argc > 2 && !band24 && std::strcmp(argv[2], "5") != 0) return 2;
  FILE *tr = std::fopen(argc > 3 ? argv[3] : "fhss.jsonl", "w");
  if (!tr) return 1;
  const char *tx_mode_str = (argc > 4 && argv[4][0] != '\0') ? argv[4] : kDefaultTxMode;
  const int tx_pwr_offset_qdb = (argc > 5 && argv[5][0] != '\0') ? std::atoi(argv[5]) : 0;
  const uint8_t my_ta[6] = {0x02, 0x42, 0x75, 0x05, 0xd6, uint8_t(master ? 1 : 2)};
  const uint8_t peer_ta[6] = {0x02, 0x42, 0x75, 0x05, 0xd6, uint8_t(master ? 2 : 1)};
  const std::vector<uint8_t> chs = band24
      ? std::vector<uint8_t>{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13}
      : std::vector<uint8_t>{36, 40, 44, 48, 52, 56, 149};
  const std::vector<uint8_t> rv = band24 ? std::vector<uint8_t>{1, 6, 11}
                                         : std::vector<uint8_t>{36, 44, 52, 149};
  const uint64_t silent = band24 ? 3 : 4;
  if (std::gcd(silent, chs.size()) != 1) { std::fclose(tr); return 2; }

  libusb_context *ctx = nullptr;
  if (libusb_init(&ctx) != 0) { std::fclose(tr); return 1; }
  libusb_device_handle *h = libusb_open_device_with_vid_pid(ctx, 0x0b05, 0x17d2);
  if (!h) { libusb_exit(ctx); std::fclose(tr); return 1; }
  libusb_set_auto_detach_kernel_driver(h, 1);
  if (libusb_claim_interface(h, 0) != 0) { libusb_close(h); libusb_exit(ctx); std::fclose(tr); return 1; }

  WiFiDriver drv(std::make_shared<Logger>());
  auto radio = drv.CreateRadio(h, ctx, nullptr, devourer::DeviceConfig{});
  if (!radio) { libusb_release_interface(h, 0); libusb_close(h); libusb_exit(ctx); std::fclose(tr); return 1; }

  std::mutex radio_mtx, usb_mtx, trk_mtx;
  std::atomic<bool> radio_active{true};
  {
    std::lock_guard<std::mutex> lk(radio_mtx);
    radio->InitWrite(SelectedChannel{.Channel = rv[0], .ChannelOffset = 0, .ChannelWidth = CHANNEL_WIDTH_20, .Band = 0});
    radio->SetTxMode(devourer::parse_tx_mode_str(tx_mode_str));
    if (master && tx_pwr_offset_qdb != 0) radio->SetTxPowerOffsetQdb(tx_pwr_offset_qdb);
  }

  std::mutex tx_q_mtx;
  std::deque<std::vector<uint8_t>> tx_udp_q;
  std::atomic<uint64_t> udp_q_dropped{0};
  UdpSock udp_in, udp_out;
  if (master) {
    if (!udp_in.open_bind(kUdpRxPort)) {
      std::fprintf(stderr, "bind UDP %u failed\n", kUdpRxPort);
    }
  } else {
    if (!udp_out.open_send("127.0.0.1", kUdpTxPort)) {
      std::fprintf(stderr, "open UDP %u failed\n", kUdpTxPort);
    }
  }

  const int64_t grace = int64_t((8 * silent + 2) * kSlotUs),
                dwell = int64_t(4 * silent * kSlotUs);

  std::atomic<int64_t> anchor{0}, last_rx{0};
  std::atomic<int64_t> skew_ppm_milli{0};
  std::atomic<uint32_t> peer_ep{0};
  TraceRing rx_trace;
  PktTraceRing pkt_trace;

  struct RxTracker {
    bool has_prev = false;
    uint32_t prev_epoch = 0;
    uint64_t prev_slot = 0;
    uint64_t prev_hb_seq = 0;
    int64_t prev_obs = 0;
    int64_t prev_t = 0;
    double skew_ppm = 0.0;
    double filtered_drift_ppm = 0.0;
    int outlier_streak = 0;
  } rx_trk;

  struct FecRxBlock {
    uint64_t base_seq = UINT64_MAX;
    bool got[kFecK]{};
    bool got_parity = false;
    bool recovered = false;
    uint16_t len[kFecK]{};
    uint8_t data[kFecK][kMaxStreamPayload]{};
    uint16_t parity_len = 0;
    uint8_t parity[kMaxStreamPayload + 2]{};
  };
  FecRxBlock fec_rx[8]{};

  std::thread udp_tx_thread([&] {
    if (!master || udp_in.fd < 0) return;
    std::vector<uint8_t> buf(kMaxStreamPayload);
    while (!g_stop.load(std::memory_order_acquire)) {
      const ssize_t n = ::recv(udp_in.fd, buf.data(), buf.size(), 0);
      if (n > 0) {
        std::lock_guard<std::mutex> lk(tx_q_mtx);
        if (tx_udp_q.size() >= kMaxTxQueue) {
          tx_udp_q.pop_front();
          udp_q_dropped.fetch_add(1, std::memory_order_relaxed);
        }
        tx_udp_q.emplace_back(buf.begin(), buf.begin() + n);
      }
    }
  });

  std::thread pump([&] {
    while (!g_stop.load(std::memory_order_acquire)) {
      timeval tv{0, 25000};
      std::lock_guard<std::mutex> lk(usb_mtx);
      if (ctx) libusb_handle_events_timeout_completed(ctx, &tv, nullptr);
    }
  });

  std::thread rx([&] {
    {
      std::lock_guard<std::mutex> lk(radio_mtx);
      if (!radio_active.load(std::memory_order_acquire)) return;
    }
    radio->StartRxLoop([&](const Packet &pkt) {
      if (!radio_active.load(std::memory_order_acquire)) return;
      if (master || pkt.RxAtrib.pkt_rpt_type != RX_PACKET_TYPE::NORMAL_RX ||
          pkt.RxAtrib.crc_err || pkt.RxAtrib.icv_err) return;
      const size_t fcs = pkt.RxAtrib.fcs_present ? 4 : 0;
      if (pkt.Data.size() < 24 + fcs ||
          std::memcmp(pkt.Data.data() + 10, peer_ta, 6) != 0) return;

      const uint8_t *body = pkt.Data.data() + 24;
      const size_t body_len = pkt.Data.size() - 24 - fcs;

      if (body_len >= sizeof(StreamHdr)) {
        StreamHdr sh{};
        std::memcpy(&sh, body, sizeof(sh));
        if (sh.magic == kStreamMagic &&
            sh.len > 0 &&
            sh.len <= kMaxStreamPayload &&
            body_len == sizeof(sh) + sh.len) {
          const int64_t rx_t = now_us();
          const int64_t an = anchor.load(std::memory_order_acquire);
          last_rx.store(rx_t, std::memory_order_release);
          const double sppm = double(skew_ppm_milli.load(std::memory_order_acquire)) / 1000.0;
          uint64_t est_slot = 0;
          if (an != 0 && rx_t > an) {
            const int64_t sync_dt = wall_to_sync_elapsed_us(rx_t - an, sppm);
            if (sync_dt > 0) est_slot = uint64_t(sync_dt) / kSlotUs;
          }
          pkt_trace.push(PktTraceRec{
              rx_t, PktEvKind::RX_STR, sh.seq, est_slot, sh.len,
              slot_ch(est_slot, chs), static_cast<int8_t>(pkt.RxAtrib.rssi[0]),
              pkt.RxAtrib.stbc, pkt.RxAtrib.sgi});
              if ((sh.reserved & kFecFlag) == 0) {
                if (udp_out.fd >= 0) {
                  ::sendto(udp_out.fd, body + sizeof(sh), sh.len, 0,
                           reinterpret_cast<const sockaddr *>(&udp_out.addr),
                           sizeof(udp_out.addr));
                }
                return;
              }
    
              const uint16_t idx = sh.reserved & 0x00FFu;
              if (idx > kFecK) return;
              const uint64_t block_base = (idx == kFecK) ? sh.seq : (sh.seq - idx);
              FecRxBlock &blk = fec_rx[(block_base / kFecK) % 8];
              if (blk.base_seq != block_base) {
                blk = FecRxBlock{};
                blk.base_seq = block_base;
	      }

              const uint8_t *payload = body + sizeof(sh);
              if (idx < kFecK) {
                if (!blk.got[idx]) {
                  blk.got[idx] = true;
                  blk.len[idx] = sh.len;
                  std::memcpy(blk.data[idx], payload, sh.len);
                  if (udp_out.fd >= 0) {
                    ::sendto(udp_out.fd, payload, sh.len, 0,
                             reinterpret_cast<const sockaddr *>(&udp_out.addr),
                             sizeof(udp_out.addr));
                  }
                }
              } else if (sh.len >= 2 && sh.len <= kMaxStreamPayload + 2) {
                blk.got_parity = true;
                blk.parity_len = sh.len - 2;
                std::memcpy(blk.parity, payload, sh.len);
              }
   
              if (!blk.recovered && blk.got_parity) {
                size_t present = 0;
                size_t miss = kFecK;
                for (size_t i = 0; i < kFecK; ++i) {
                if (blk.got[i]) ++present;
                  else miss = i;
                }
                if (present == kFecK - 1 && miss < kFecK) {
                  uint16_t rec_len = uint16_t(blk.parity[0]) | (uint16_t(blk.parity[1]) << 8);
                  for (size_t i = 0; i < kFecK; ++i) {
                  if (i != miss) rec_len ^= blk.len[i];
                    if (i != miss) rec_len ^= blk.len[i];
                  }
                  if (rec_len > 0 && rec_len <= kMaxStreamPayload && rec_len <= blk.parity_len) {
                    for (size_t b = 0; b < rec_len; ++b) {
                      uint8_t v = blk.parity[2 + b];
                      for (size_t i = 0; i < kFecK; ++i) {
                        if (i != miss && b < blk.len[i]) v ^= blk.data[i][b];
                      }
                      blk.data[miss][b] = v;
                    }
                    blk.got[miss] = true;
                    blk.len[miss] = rec_len;
                    blk.recovered = true;
                    if (udp_out.fd >= 0) {
                      ::sendto(udp_out.fd, blk.data[miss], rec_len, 0,
                               reinterpret_cast<const sockaddr *>(&udp_out.addr),
                               sizeof(udp_out.addr));
                    }
                  }
                }
          }
          return;
        }
      }

      if (body_len < sizeof(Marker)) return;
      Marker m{};
      std::memcpy(&m, body + body_len - sizeof(Marker), sizeof(m));
      if (m.magic != kMagic || m.phase >= kSlotUs || m.tag != tag_of(m)) return;

      const int64_t t = now_us();
      const int64_t obs = t - m.phase - int64_t(m.slot * kSlotUs);
      const int64_t prev_a = anchor.load(std::memory_order_acquire);
      const int64_t prev_lr = last_rx.load(std::memory_order_acquire);
      const uint32_t prev_ep = peer_ep.load(std::memory_order_acquire);

      std::lock_guard<std::mutex> tlk(trk_mtx);
      const int64_t dt_since_prev = rx_trk.has_prev ? std::max<int64_t>(1, t - rx_trk.prev_t) : 0;
      const int64_t expected_obs =
          (prev_a == 0) ? obs : (prev_a + int64_t(std::llround(double(dt_since_prev) * (rx_trk.skew_ppm * 1e-6))));
      const int64_t raw_err = (prev_a == 0) ? 0 : (obs - expected_obs);

      const bool epoch_or_gap_reset =
          (prev_a == 0 || prev_ep != m.epoch || (t - prev_lr) >= grace || m.slot < rx_trk.prev_slot);
      bool snap = epoch_or_gap_reset;
      if (!snap && std::abs(raw_err) > 6000) {
        snap = true;
        rx_trk.outlier_streak = 0;
      } else if (!snap && std::abs(raw_err) > 2500) {
        ++rx_trk.outlier_streak;
        if (rx_trk.outlier_streak >= 2) {
          snap = true;
          rx_trk.outlier_streak = 0;
        }
      } else {
        rx_trk.outlier_streak = 0;
      }

      int64_t drift_us = 0;
      double inst_drift_ppm = 0.0;
      uint64_t missed_slots = 0;
      uint64_t missed_hb = 0;

      if (snap) {
        rx_trk.skew_ppm = 0.0;
        rx_trk.filtered_drift_ppm = 0.0;
      } else if (rx_trk.has_prev && rx_trk.prev_epoch == m.epoch && m.slot > rx_trk.prev_slot) {
        const uint64_t slot_delta = m.slot - rx_trk.prev_slot;
        missed_slots = slot_delta - 1;
        if (m.hb_seq > rx_trk.prev_hb_seq) {
          missed_hb = (m.hb_seq - rx_trk.prev_hb_seq) - 1;
        } else if (slot_delta >= silent) {
          missed_hb = (slot_delta / silent) - 1;
        }

        drift_us = obs - rx_trk.prev_obs;
        const double span_us = double(slot_delta) * double(kSlotUs);
        if (span_us > 0.0) {
          inst_drift_ppm = (double(drift_us) / span_us) * 1e6;
          const double dt_sec = std::max(1e-3, double(dt_since_prev) * 1e-6);
          if (missed_hb == 0 && dt_since_prev >= 100000) {
            const double err_ppm_sample = std::clamp(
                (double(raw_err) / double(dt_since_prev)) * 1e6, -200.0, 200.0);
            rx_trk.skew_ppm = std::clamp(
                rx_trk.skew_ppm + 0.05 * err_ppm_sample, -kMaxSkewPpm, kMaxSkewPpm);
          }
          const double alpha = std::clamp(dt_sec / (dt_sec + 0.5), 0.05, 0.6);
          rx_trk.filtered_drift_ppm =
              (1.0 - alpha) * rx_trk.filtered_drift_ppm + alpha * std::clamp(inst_drift_ppm, -500.0, 500.0);
        }
      }

      const int64_t err = snap ? 0 : raw_err;
      const int64_t step_gain_div = (std::abs(err) > 2500) ? 2 : 4;
      const int64_t next_a = snap
          ? obs
          : (expected_obs + std::clamp<int64_t>(err, -4000, 4000) / step_gain_div);

      rx_trk.has_prev = true;
      rx_trk.prev_epoch = m.epoch;
      rx_trk.prev_slot = m.slot;
      rx_trk.prev_hb_seq = m.hb_seq;
      rx_trk.prev_obs = obs;
      rx_trk.prev_t = t;

      anchor.store(next_a, std::memory_order_release);
      skew_ppm_milli.store(int64_t(std::llround(rx_trk.skew_ppm * 1000.0)), std::memory_order_release);
      peer_ep.store(m.epoch, std::memory_order_release);
      last_rx.store(t, std::memory_order_release);

      const double reported_ppm = (rx_trk.filtered_drift_ppm != 0.0)
          ? rx_trk.filtered_drift_ppm
          : rx_trk.skew_ppm;

      rx_trace.push(TraceRec{
          t, err, drift_us, reported_ppm, m.slot, missed_slots, missed_hb, m.hb_seq,
          slot_ch(m.slot, chs), pkt.RxAtrib.rssi[0], pkt.RxAtrib.stbc, pkt.RxAtrib.sgi});
    });
  });

  const int64_t t0 = now_us();
  const uint32_t epoch = uint32_t(t0);
  uint64_t cur = UINT64_MAX;
  uint64_t hb_seq = 0;
  uint64_t stream_seq = 0;
  uint64_t fec_tx_base = 1;
  size_t fec_tx_cnt = 0;
  uint16_t fec_tx_len_xor = 0;
  std::vector<uint8_t> fec_tx_xor(kMaxStreamPayload, 0);
  size_t slot_tx_count = 0;
  bool sent = false, was_locked = false;
  size_t rvi = 0;
  int64_t next_rv = 0, next_flush = t0 + 500000;

  while (!g_stop.load(std::memory_order_acquire)) {
    rx_trace.drain(tr);
    pkt_trace.drain(tr);
    const uint64_t q_lost = udp_q_dropped.exchange(0, std::memory_order_acq_rel);
    if (q_lost > 0) {
      std::fprintf(tr, "{\"t_us\":%lld,\"ev\":\"udp_drop\",\"dropped\":%llu}\n",
                   (long long)now_us(), (unsigned long long)q_lost);
    }
    const int64_t t = now_us();
    const int64_t lr = last_rx.load(std::memory_order_acquire);
    const int64_t an = anchor.load(std::memory_order_acquire);
    const double skew_ppm = double(skew_ppm_milli.load(std::memory_order_acquire)) / 1000.0;
    const int64_t org = master ? t0 : an;
    const bool locked = master || (lr > 0 && (t - lr) < grace && an != 0);

    if (locked != was_locked) {
      was_locked = locked;
      const int64_t age_us = (lr > 0) ? (t - lr) : -1;
      std::fprintf(tr, "{\"t_us\":%lld,\"ev\":\"%s\",\"since_rx_us\":%lld}\n",
                   (long long)t, locked ? "track" : "lost", (long long)age_us);
    }

    if (locked) {
      const int64_t raw_dt = std::max<int64_t>(0, t - org);
      const int64_t sync_dt = master ? raw_dt : wall_to_sync_elapsed_us(raw_dt, skew_ppm);
      const int64_t hop_dt = master ? sync_dt : (sync_dt + kSlaveHopLeadUs);
      const uint64_t slot = uint64_t(std::max<int64_t>(0, hop_dt)) / kSlotUs;

      if (cur == UINT64_MAX || slot > cur) {
        const uint64_t prev_slot = cur;
        cur = slot;
        sent = false;
        slot_tx_count = 0;
        const uint8_t ch = slot_ch(cur, chs);
        const int64_t rt0 = now_us();
        {
          std::lock_guard<std::mutex> lk(radio_mtx);
          if (radio_active.load(std::memory_order_acquire)) {
            radio->FastRetune(ch, true);
          }
        }
        const uint64_t skipped = (prev_slot != UINT64_MAX && cur > prev_slot + 1)
                                     ? (cur - prev_slot - 1)
                                     : 0;
        std::fprintf(
            tr,
            "{\"t_us\":%lld,\"ev\":\"hop\",\"slot\":%llu,\"ch\":%u,\"rt_us\":%lld,\"skipped_slots\":%llu}\n",
            (long long)t, (unsigned long long)cur, ch, (long long)(now_us() - rt0),
            (unsigned long long)skipped);
      }

      const bool is_hb_slot = ((cur % silent) == 0);
      if (master && !sent && is_hb_slot) {
        const uint32_t hb_phase = compute_phase(now_us(), org, cur, master, skew_ppm);
        sent = true;
        if (hb_phase <= 3500) {
          ++hb_seq;
          send_beacon(radio.get(), radio_mtx, my_ta, epoch, cur, hb_phase, hb_seq);
          std::fprintf(
              tr,
              "{\"t_us\":%lld,\"ev\":\"hb\",\"slot\":%llu,\"phase\":%u,\"hb_seq\":%llu}\n",
              (long long)now_us(), (unsigned long long)cur, hb_phase, (unsigned long long)hb_seq);
        }
      }

      const uint32_t tx_phase_limit = uint32_t(kSlotUs - kTxGuardUs);
      while (master && slot_tx_count < kMaxPacketsPerSlot) {
        const uint32_t cur_phase = compute_phase(now_us(), org, cur, master, skew_ppm);
        if (cur_phase < kTxStartDelayUs) break;
        if (cur_phase >= tx_phase_limit) break;
        std::vector<uint8_t> pkt_out;
        {
          std::lock_guard<std::mutex> lk(tx_q_mtx);
          if (tx_udp_q.empty()) break;
          pkt_out = std::move(tx_udp_q.front());
          tx_udp_q.pop_front();
        }
        if (!pkt_out.empty()) {
          const uint64_t next_seq = ++stream_seq;
          const uint8_t cur_ch = slot_ch(cur, chs);
          const auto plen = static_cast<uint16_t>(pkt_out.size());
          if (fec_tx_cnt == 0) {
            fec_tx_base = next_seq;
            fec_tx_len_xor = 0;
            std::fill(fec_tx_xor.begin(), fec_tx_xor.end(), 0);
          }
          const auto idx = static_cast<uint16_t>(fec_tx_cnt);
          send_stream_frame(radio.get(), radio_mtx, my_ta, next_seq,
                            pkt_out.data(), plen, uint16_t(kFecFlag | idx));
          pkt_trace.push(PktTraceRec{
              now_us(), PktEvKind::TX_STR, next_seq, cur, plen, cur_ch, -128, 0, 0});
          ++slot_tx_count;
          std::this_thread::sleep_for(std::chrono::microseconds(kTxPaceUs));
	  
          fec_tx_len_xor ^= plen;
          for (size_t b = 0; b < plen; ++b) fec_tx_xor[b] ^= pkt_out[b];
          ++fec_tx_cnt;
          if (fec_tx_cnt == kFecK) {
            uint16_t max_xor = 0;
            for (size_t b = 0; b < kMaxStreamPayload; ++b) {
              if (fec_tx_xor[b] != 0) max_xor = uint16_t(b + 1);
            }
            std::vector<uint8_t> par(2 + max_xor);
            par[0] = uint8_t(fec_tx_len_xor & 0xFFu);
            par[1] = uint8_t((fec_tx_len_xor >> 8) & 0xFFu);
            if (max_xor > 0) std::memcpy(par.data() + 2, fec_tx_xor.data(), max_xor);
            send_stream_frame(radio.get(), radio_mtx, my_ta, fec_tx_base,
                              par.data(), static_cast<uint16_t>(par.size()),
                              uint16_t(kFecFlag | kFecK));
            ++slot_tx_count;
            std::this_thread::sleep_for(std::chrono::microseconds(kTxPaceUs));
            fec_tx_cnt = 0;
          }
        }
      }
    } else {
      cur = UINT64_MAX;
      if (t >= next_rv) {
        const uint8_t ch = rv[rvi++ % rv.size()];
        {
          std::lock_guard<std::mutex> lk(radio_mtx);
          if (radio_active.load(std::memory_order_acquire)) {
            radio->FastRetune(ch, true);
          }
        }
        next_rv = t + dwell;
        std::fprintf(tr, "{\"t_us\":%lld,\"ev\":\"acq\",\"ch\":%u}\n", (long long)t, ch);
      }
    }

    if (t >= next_flush) {
      std::fflush(tr);
      next_flush = t + 500000;
    }
    std::this_thread::sleep_for(std::chrono::microseconds(250));
  }

  g_stop.store(true, std::memory_order_release);
  radio_active.store(false, std::memory_order_release);
  {
    std::lock_guard<std::mutex> lk(radio_mtx);
    radio->StopRxLoop();
  }
  udp_tx_thread.join();
  rx.join();
  pump.join();
  udp_in.close_sock();
  udp_out.close_sock();
  rx_trace.drain(tr);
  pkt_trace.drain(tr);
  std::fflush(tr);
  std::fclose(tr);
  {
    std::lock_guard<std::mutex> lk(radio_mtx);
    radio->Stop();
    radio.reset();
  }
  {
    std::lock_guard<std::mutex> lk(usb_mtx);
    libusb_release_interface(h, 0);
    libusb_close(h);
    libusb_exit(ctx);
  }
}
