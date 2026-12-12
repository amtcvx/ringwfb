/*
g++ -std=c++20 -O3 -march=native fhss_mono_V3.cpp -I../devourer/src ../devourer/build/libdevourer.a $(pkg-config --cflags --libs libusb-1.0) -lpthread -o fhss_mono_V3

Options (variables d'environnement, tracées dans l'événement "cfg" en tête de log) :
  FHSS_MASTER_RX=1   réactive la boucle RX côté master (défaut 0 : le master ignore
                     toute réception, la boucle ne fait que charger l'USB)
  FHSS_RT_PRIO=80    SCHED_FIFO pour la boucle principale (pump à prio-1) ; 0 = off
                     (nécessite root ou CAP_SYS_NICE)
  FHSS_CPU=2         épingle la boucle principale sur ce CPU ; -1 = off
  FHSS_MAX_PKTS=12   paquets max par slot (défaut 8)

Matrice A/B côté master (slave inchangé) :
  A  FHSS_MASTER_RX=1 ./fhss_mono_V3 master 5 txA.jsonl                       (= V2)
  B  ./fhss_mono_V3 master 5 txB.jsonl                                        (RX off)
  C  sudo FHSS_MASTER_RX=1 FHSS_RT_PRIO=80 FHSS_CPU=2 ./fhss_mono_V3 master 5 txC.jsonl
  D  sudo FHSS_RT_PRIO=80 FHSS_CPU=2 ./fhss_mono_V3 master 5 txD.jsonl

./fhss_mono_V2 master 5 tx.jsonl
./fhss_mono_V2 slave 5 rx.jsonl

./fhss_mono_V2 master 2.4 tx.jsonl
./fhss_mono_V2 slave 2.4 rx.jsonl


gst-launch-1.0 \
  videotestsrc is-live=true pattern=ball ! \
  video/x-raw,format=I420,width=800,height=450,framerate=30/1 ! \

gst-launch-1.0 v4l2src device=/dev/video0 ! \
  video/x-raw,format=YUY2,width=640,height=480,framerate=30/1 ! \
  videoconvert ! video/x-raw,format=I420 ! \
  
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
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <memory>
#include <mutex>
#include <numeric>
#include <thread>
#include <vector>
#include <arpa/inet.h>
#include <libusb.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sched.h>
#include <sys/mman.h>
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
constexpr size_t kMaxTxQueue = 256;
constexpr size_t kDefaultMaxPacketsPerSlot = 8;
// Tracker : une balise en retard de plus de kOutlierUs n'est appliquée que si la
// suivante confirme (la latence USB ne peut que retarder, jamais avancer).
constexpr int64_t kOutlierUs = 2500;
constexpr int64_t kSnapUs = 6000;
constexpr uint16_t kUdpRxPort = 5000;
constexpr uint16_t kUdpTxPort = 5001;
constexpr uint64_t kSeed = 0x0123456789abcdefULL, kSlotUs = 20000;
constexpr uint32_t kTxGuardUs = 2200;
// Le retune du slave dépasse 1,1 ms dans ~28 % des hops (p90 1,4 ms, p99 3,3 ms) :
// démarrer à 1,1 ms perdait ~30 % des paquets émis avant la fin du retune.
constexpr uint32_t kTxStartDelayUs = 2200;
// La balise est émise à phase fixe, après le même délai que les données.
constexpr uint32_t kHbStartPhaseUs = kTxStartDelayUs;
constexpr uint32_t kTxPaceUs = 350;
constexpr int64_t kSlaveHopLeadUs = 0;
constexpr const char *kDefaultTxMode = "MCS2/20/STBC/SGI";

constexpr std::array<uint8_t, 10> kRtapHdr = {0, 0, 10, 0, 0, 0x80, 0, 0, 0x08, 0};

std::atomic<bool> g_stop{false};

void signal_handler(int) {
  g_stop.store(true, std::memory_order_release);
}

int env_int(const char *name, int def) {
  const char *v = std::getenv(name);
  if (!v || !*v) return def;
  char *end = nullptr;
  const long x = std::strtol(v, &end, 10);
  return (end && *end == '\0') ? int(x) : def;
}

// Applique SCHED_FIFO et/ou l'affinité au thread appelant. Les threads créés
// ensuite en hériteraient : appeler après le lancement des threads secondaires.
struct RtResult {
  bool fifo_ok = true, cpu_ok = true;
};
RtResult apply_rt(int prio, int cpu) {
  RtResult r;
  if (prio > 0) {
    sched_param sp{};
    sp.sched_priority = std::clamp(prio, sched_get_priority_min(SCHED_FIFO),
                                   sched_get_priority_max(SCHED_FIFO));
    r.fifo_ok = ::pthread_setschedparam(::pthread_self(), SCHED_FIFO, &sp) == 0;
  }
  if (cpu >= 0) {
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    r.cpu_ok = ::pthread_setaffinity_np(::pthread_self(), sizeof(set), &set) == 0;
  }
  return r;
}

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

struct UdpPacket {
  uint16_t len = 0;
  std::array<uint8_t, kMaxStreamPayload> data{};
};

struct UdpSock {
  int fd = -1;
  sockaddr_in addr{};

  bool open_bind(uint16_t port) {
    fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return false;
    int reuse = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    int rcvbuf = 1 << 20;
    ::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
    std::memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port);
    if (::bind(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) < 0) {
      ::close(fd);
      fd = -1;
      return false;
    }
    timeval tv{0, 50000};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    return true;
  }

  bool open_send(const char *ip, uint16_t port) {
    fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return false;
    int sndbuf = 1 << 20;
    ::setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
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

// CLOCK_MONOTONIC_RAW : pas d'ajustement NTP/chrony, donc la dérive relative entre
// les deux machines ne vient que des quartz (au lieu de ~250 ppm mesurés).
inline int64_t now_us() noexcept {
  timespec ts;
  ::clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
  return int64_t(ts.tv_sec) * 1000000 + int64_t(ts.tv_nsec) / 1000;
}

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
  uint8_t rej;  // 1 = balise tardive mise en attente, ancre non modifiée
};

struct TraceRing {
  static constexpr size_t N = 4096;
  std::array<TraceRec, N> buf{};
  std::atomic<size_t> w{0}, r{0};
  std::atomic<uint64_t> dropped{0};

  void push(const TraceRec &x) noexcept {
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
    size_t ri = r.load(std::memory_order_relaxed);
    const size_t wi = w.load(std::memory_order_acquire);
    while (ri != wi) {
      const auto &x = buf[ri];
      std::fprintf(
          f,
          "{\"t_us\":%lld,\"ev\":\"rx\",\"slot\":%llu,\"ch\":%u,\"err_us\":%lld,"
          "\"drift_us\":%lld,\"drift_ppm\":%.2f,\"missed_slots\":%llu,"
          "\"missed_hb\":%llu,\"hb_seq\":%llu,\"rssi\":%u,\"stbc\":%u,\"sgi\":%u,"
          "\"rej\":%u}\n",
          (long long)x.t_us, (unsigned long long)x.slot, x.ch, (long long)x.err_us,
          (long long)x.drift_us, x.drift_ppm, (unsigned long long)x.missed_slots,
          (unsigned long long)x.missed_hb, (unsigned long long)x.hb_seq,
          x.rssi, x.stbc, x.sgi, x.rej);
      ri = (ri + 1) % N;
    }
    r.store(ri, std::memory_order_release);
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
  std::array<PktTraceRec, N> buf{};
  std::atomic<size_t> w{0}, r{0};
  std::atomic<uint64_t> dropped{0};

  void push(const PktTraceRec &x) noexcept {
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
                   (long long)now_us(), (unsigned long long)lost_now);
    }
    size_t ri = r.load(std::memory_order_relaxed);
    const size_t wi = w.load(std::memory_order_acquire);
    while (ri != wi) {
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
      ri = (ri + 1) % N;
    }
    r.store(ri, std::memory_order_release);
  }
};

inline uint64_t mix64(uint64_t x) noexcept {
  x ^= x >> 33;
  x *= 0xff51afd7ed558ccdULL;
  x ^= x >> 33;
  x *= 0xc4ceb9fe1a85ec53ULL;
  return x ^ (x >> 33);
}

inline uint32_t tag_of(const Marker &m) noexcept {
  return uint32_t(mix64(kSeed ^ m.slot ^ (uint64_t(m.epoch) << 32) ^
                       m.phase ^ m.hb_seq));
}

inline uint8_t slot_ch(uint64_t slot, const std::vector<uint8_t> &chs) noexcept {
  return chs[size_t(mix64(slot ^ kSeed) % chs.size())];
}

inline uint32_t compute_phase(int64_t t_us, int64_t org_us, uint64_t slot) noexcept {
  const int64_t dt = std::max<int64_t>(0, t_us - org_us);
  return uint32_t(std::clamp<int64_t>(
      dt - int64_t(slot * kSlotUs), 0, int64_t(kSlotUs - 1)));
}

void build_mac_hdr(uint8_t hdr[24], const uint8_t ta[6]) noexcept {
  static constexpr uint8_t kBase[24] = {
      0x40, 0, 0, 0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
      0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
  std::memcpy(hdr, kBase, 24);
  std::memcpy(hdr + 10, ta, 6);
  std::memcpy(hdr + 16, ta, 6);
}

void send_beacon(IRadio *r, std::mutex &rmtx, const uint8_t ta[6],
                 uint32_t epoch, uint64_t slot, uint32_t phase, uint64_t hb_seq) {
  std::array<uint8_t, sizeof(kRtapHdr) + 24 + sizeof(Marker)> f{};
  std::memcpy(f.data(), kRtapHdr.data(), kRtapHdr.size());
  build_mac_hdr(f.data() + kRtapHdr.size(), ta);
  Marker m{kMagic, epoch, slot, phase, 0, hb_seq};
  m.tag = tag_of(m);
  std::memcpy(f.data() + kRtapHdr.size() + 24, &m, sizeof(m));

  std::lock_guard<std::mutex> lk(rmtx);
  if (r && !g_stop.load(std::memory_order_acquire)) {
    r->send_packet(f.data(), f.size());
  }
}

void send_stream_frame(IRadio *r, std::mutex &rmtx, const uint8_t ta[6],
                       uint64_t seq, const uint8_t *payload, uint16_t len) {
  if (!payload || len == 0 || len > kMaxStreamPayload) return;
  std::array<uint8_t, sizeof(kRtapHdr) + 24 + sizeof(StreamHdr) + kMaxStreamPayload> f{};
  const size_t total = kRtapHdr.size() + 24 + sizeof(StreamHdr) + len;
  std::memcpy(f.data(), kRtapHdr.data(), kRtapHdr.size());
  build_mac_hdr(f.data() + kRtapHdr.size(), ta);
  StreamHdr sh{seq, kStreamMagic, len, 0};
  std::memcpy(f.data() + kRtapHdr.size() + 24, &sh, sizeof(sh));
  std::memcpy(f.data() + kRtapHdr.size() + 24 + sizeof(sh), payload, len);

  std::lock_guard<std::mutex> lk(rmtx);
  if (r && !g_stop.load(std::memory_order_acquire)) {
    r->send_packet(f.data(), total);
  }
}
}  // namespace

int main(int argc, char **argv) {
  std::signal(SIGINT, signal_handler);
  std::signal(SIGTERM, signal_handler);

  const bool master = argc > 1 && std::strcmp(argv[1], "master") == 0;
  const bool band24 = argc > 2 && std::strcmp(argv[2], "2.4") == 0;
  if (argc > 2 && !band24 && std::strcmp(argv[2], "5") != 0) return 2;

  FILE *tr = std::fopen(argc > 3 ? argv[3] : "fhss.jsonl", "w");
  if (!tr) return 1;
  std::array<char, 65536> file_buf{};
  std::setvbuf(tr, file_buf.data(), _IOFBF, file_buf.size());

  const char *tx_mode_str = (argc > 4 && argv[4][0] != '\0') ? argv[4] : kDefaultTxMode;

  const bool master_rx = env_int("FHSS_MASTER_RX", 0) != 0;
  const int rt_prio = std::max(0, env_int("FHSS_RT_PRIO", 0));
  const int rt_cpu = env_int("FHSS_CPU", -1);
  const size_t max_pkts =
      size_t(std::clamp(env_int("FHSS_MAX_PKTS", int(kDefaultMaxPacketsPerSlot)), 1, 64));
  const bool run_rx = !master || master_rx;

  const uint8_t my_ta[6] = {0x02, 0x42, 0x75, 0x05, 0xd6, uint8_t(master ? 1 : 2)};
  const uint8_t peer_ta[6] = {0x02, 0x42, 0x75, 0x05, 0xd6, uint8_t(master ? 2 : 1)};
  // Canal 40 retiré en 5 GHz : 19 % de perte mesurée (RSSI plus bas), contre < 1 % ailleurs.
  // ATTENTION : master et slave doivent utiliser exactement la même liste (le canal d'un
  // slot est mix64(slot) % chs.size()), donc il faut déployer ce patch des deux côtés.
  const std::vector<uint8_t> chs = band24
      ? std::vector<uint8_t>{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13}
      : std::vector<uint8_t>{36, 44, 48, 52, 56, 60, 64, 100, 104, 108, 149, 153};
  const std::vector<uint8_t> rv = band24 ? std::vector<uint8_t>{1, 6, 11}
                                         : std::vector<uint8_t>{36, 44, 149, 153};
  const uint64_t silent = band24 ? 3 : 4;

  libusb_context *ctx = nullptr;
  if (libusb_init(&ctx) != 0) {
    std::fclose(tr);
    return 1;
  }
  libusb_device_handle *h = libusb_open_device_with_vid_pid(ctx, 0x0b05, 0x17d2);
  if (!h) {
    libusb_exit(ctx);
    std::fclose(tr);
    return 1;
  }
  libusb_set_auto_detach_kernel_driver(h, 1);
  if (libusb_claim_interface(h, 0) != 0) {
    libusb_close(h);
    libusb_exit(ctx);
    std::fclose(tr);
    return 1;
  }

  WiFiDriver drv(std::make_shared<Logger>());
  auto radio = drv.CreateRadio(h, ctx, nullptr, devourer::DeviceConfig{});
  if (!radio) {
    libusb_release_interface(h, 0);
    libusb_close(h);
    libusb_exit(ctx);
    std::fclose(tr);
    return 1;
  }

  std::mutex radio_mtx, usb_mtx, trk_mtx;
  std::atomic<bool> radio_active{true};
  {
    std::lock_guard<std::mutex> lk(radio_mtx);
    radio->InitWrite(SelectedChannel{
        .Channel = rv[0], .ChannelOffset = 0, .ChannelWidth = CHANNEL_WIDTH_20, .Band = 0});
    radio->SetTxMode(devourer::parse_tx_mode_str(tx_mode_str));
  }

  std::mutex tx_q_mtx;
  std::deque<UdpPacket> tx_udp_q;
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
  std::atomic<uint32_t> peer_ep{0};
  TraceRing rx_trace;
  PktTraceRing pkt_trace;

  struct RxTracker {
    bool has_prev = false;
    uint32_t prev_epoch = 0;
    uint64_t prev_slot = 0;
    uint64_t prev_hb_seq = 0;
    // Dernière observation acceptée : une balise rejetée ne sert ni à l'ancre ni à
    // la dérive, sinon la suivante hérite d'un drift_us faux (cf. slot 388 en V2).
    int64_t prev_obs = 0;
    uint64_t prev_obs_slot = 0;
    int64_t prev_t = 0;
    double filtered_drift_ppm = 0.0;
    int outlier_streak = 0;
  } rx_trk;

  std::thread udp_tx_thread([&] {
    if (!master || udp_in.fd < 0) return;
    UdpPacket pkt{};
    while (!g_stop.load(std::memory_order_acquire)) {
      const ssize_t n = ::recv(udp_in.fd, pkt.data.data(), pkt.data.size(), 0);
      if (n > 0 && static_cast<size_t>(n) <= kMaxStreamPayload) {
        pkt.len = static_cast<uint16_t>(n);
        std::lock_guard<std::mutex> lk(tx_q_mtx);
        if (tx_udp_q.size() >= kMaxTxQueue) {
          tx_udp_q.pop_front();
          udp_q_dropped.fetch_add(1, std::memory_order_relaxed);
        }
        tx_udp_q.push_back(pkt);
      }
    }
  });

  std::thread pump([&] {
    // Le pump complète les transferts USB (TX compris) : juste sous la boucle principale.
    if (rt_prio > 1) apply_rt(rt_prio - 1, -1);
    while (!g_stop.load(std::memory_order_acquire)) {
      timeval tv{0, 15000};
      std::lock_guard<std::mutex> lk(usb_mtx);
      if (ctx) libusb_handle_events_timeout_completed(ctx, &tv, nullptr);
    }
  });

  std::thread rx([&] {
    if (!run_rx || !radio_active.load(std::memory_order_acquire)) return;
    radio->StartRxLoop([&](const Packet &pkt) {
      if (!radio_active.load(std::memory_order_acquire)) return;
      if (master || pkt.RxAtrib.pkt_rpt_type != RX_PACKET_TYPE::NORMAL_RX ||
          pkt.RxAtrib.crc_err || pkt.RxAtrib.icv_err) {
        return;
      }
      const size_t fcs = pkt.RxAtrib.fcs_present ? 4 : 0;
      if (pkt.Data.size() < 24 + fcs ||
          std::memcmp(pkt.Data.data() + 10, peer_ta, 6) != 0) {
        return;
      }

      const uint8_t *body = pkt.Data.data() + 24;
      const size_t body_len = pkt.Data.size() - 24 - fcs;

      if (body_len >= sizeof(StreamHdr)) {
        StreamHdr sh{};
        std::memcpy(&sh, body, sizeof(sh));
        if (sh.magic == kStreamMagic && sh.len > 0 && sh.len <= kMaxStreamPayload &&
            body_len == sizeof(sh) + sh.len) {
          const int64_t rx_t = now_us();
          const int64_t an = anchor.load(std::memory_order_acquire);
          uint64_t est_slot = 0;
          if (an != 0 && rx_t > an) est_slot = uint64_t(rx_t - an) / kSlotUs;
          pkt_trace.push(PktTraceRec{
              rx_t, PktEvKind::RX_STR, sh.seq, est_slot, sh.len,
              slot_ch(est_slot, chs), static_cast<int8_t>(pkt.RxAtrib.rssi[0]),
              pkt.RxAtrib.stbc, pkt.RxAtrib.sgi});
          if (udp_out.fd >= 0) {
            ::sendto(udp_out.fd, body + sizeof(sh), sh.len, MSG_DONTWAIT,
                     reinterpret_cast<const sockaddr *>(&udp_out.addr),
                     sizeof(udp_out.addr));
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
      const int64_t dt_since_prev =
          rx_trk.has_prev ? std::max<int64_t>(1, t - rx_trk.prev_t) : 0;
      const int64_t expected_obs = (prev_a == 0) ? obs : prev_a;
      const int64_t raw_err = (prev_a == 0) ? 0 : (obs - expected_obs);

      const bool epoch_or_gap_reset =
          (prev_a == 0 || prev_ep != m.epoch || (t - prev_lr) >= grace ||
           m.slot < rx_trk.prev_slot);
      bool snap = epoch_or_gap_reset;
      bool rejected = false;
      if (snap) {
        rx_trk.outlier_streak = 0;
      } else if (std::abs(raw_err) > kSnapUs) {
        snap = true;
        rx_trk.outlier_streak = 0;
      } else if (raw_err > kOutlierUs) {
        // Retard isolé : on n'y touche pas ; deux de suite = vrai saut, on recale.
        if (++rx_trk.outlier_streak >= 2) {
          snap = true;
          rx_trk.outlier_streak = 0;
        } else {
          rejected = true;
        }
      } else {
        // Écart en avance (même > 2,5 ms) : pas imputable à l'USB, appliqué normalement.
        rx_trk.outlier_streak = 0;
      }

      int64_t drift_us = 0;
      double inst_drift_ppm = 0.0;
      uint64_t missed_slots = 0;
      uint64_t missed_hb = 0;

      if (snap) {
        rx_trk.filtered_drift_ppm = 0.0;
      } else if (rx_trk.has_prev && rx_trk.prev_epoch == m.epoch &&
                 m.slot > rx_trk.prev_slot) {
        const uint64_t slot_delta = m.slot - rx_trk.prev_slot;
        missed_slots = slot_delta - 1;
        if (m.hb_seq > rx_trk.prev_hb_seq) {
          missed_hb = (m.hb_seq - rx_trk.prev_hb_seq) - 1;
        } else if (slot_delta >= silent) {
          missed_hb = (slot_delta / silent) - 1;
        }

        const uint64_t obs_delta =
            (m.slot > rx_trk.prev_obs_slot) ? (m.slot - rx_trk.prev_obs_slot) : 0;
        if (!rejected) drift_us = obs - rx_trk.prev_obs;
        const double span_us = double(obs_delta) * double(kSlotUs);
        if (!rejected && span_us > 0.0) {
          inst_drift_ppm = (double(drift_us) / span_us) * 1e6;
          const double dt_sec = std::max(1e-3, double(dt_since_prev) * 1e-6);
          const double alpha = std::clamp(dt_sec / (dt_sec + 0.5), 0.05, 0.6);
          rx_trk.filtered_drift_ppm =
              (1.0 - alpha) * rx_trk.filtered_drift_ppm +
              alpha * std::clamp(inst_drift_ppm, -500.0, 500.0);
        }
      }

      // err tracé = écart brut, y compris pour une balise rejetée (pour l'analyse).
      const int64_t err = snap ? 0 : raw_err;
      const int64_t step_gain_div = (std::abs(err) > kOutlierUs) ? 2 : 4;
      const int64_t next_a =
          snap       ? obs
          : rejected ? expected_obs
                     : (expected_obs + std::clamp<int64_t>(err, -4000, 4000) / step_gain_div);

      rx_trk.has_prev = true;
      rx_trk.prev_epoch = m.epoch;
      rx_trk.prev_slot = m.slot;
      rx_trk.prev_hb_seq = m.hb_seq;
      if (!rejected) {
        rx_trk.prev_obs = obs;
        rx_trk.prev_obs_slot = m.slot;
        rx_trk.prev_t = t;
      }

      anchor.store(next_a, std::memory_order_release);
      peer_ep.store(m.epoch, std::memory_order_release);
      last_rx.store(t, std::memory_order_release);

      const double reported_ppm = rx_trk.filtered_drift_ppm;

      rx_trace.push(TraceRec{
          t, err, drift_us, reported_ppm, m.slot, missed_slots, missed_hb, m.hb_seq,
          slot_ch(m.slot, chs), pkt.RxAtrib.rssi[0], pkt.RxAtrib.stbc, pkt.RxAtrib.sgi,
          uint8_t(rejected ? 1 : 0)});
    });
  });

  // Après la création des threads secondaires, pour qu'ils n'héritent ni de la
  // politique FIFO ni de l'affinité.
  const bool want_rt = rt_prio > 0 || rt_cpu >= 0;
  const bool locked_mem = want_rt && ::mlockall(MCL_CURRENT | MCL_FUTURE) == 0;
  const RtResult rt = apply_rt(rt_prio, rt_cpu);
  std::fprintf(tr,
               "{\"t_us\":%lld,\"ev\":\"cfg\",\"role\":\"%s\",\"master_rx\":%d,"
               "\"rx_loop\":%d,\"rt_prio\":%d,\"rt_ok\":%d,\"cpu\":%d,\"cpu_ok\":%d,"
               "\"mlock\":%d,\"max_pkts\":%zu,\"tx_mode\":\"%s\"}\n",
               (long long)now_us(), master ? "master" : "slave", master_rx ? 1 : 0,
               run_rx ? 1 : 0, rt_prio, rt.fifo_ok ? 1 : 0, rt_cpu, rt.cpu_ok ? 1 : 0,
               locked_mem ? 1 : 0, max_pkts, tx_mode_str);
  if (!rt.fifo_ok || !rt.cpu_ok) {
    std::fprintf(stderr, "warning: SCHED_FIFO/affinity refused (root or CAP_SYS_NICE?)\n");
  }

  const int64_t t0 = now_us();
  const uint32_t epoch = uint32_t(t0);
  uint64_t cur = UINT64_MAX;
  uint8_t cur_ch = rv[0];
  uint64_t hb_seq = 0;
  uint64_t stream_seq = 0;
  size_t slot_tx_count = 0;
  bool sent = false, was_locked = false;
  size_t rvi = 0;
  int64_t next_rv = 0, next_flush = t0 + 500000;
  UdpPacket pkt_out{};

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
    const int64_t org = master ? t0 : an;
    const bool locked = master || (lr > 0 && (t - lr) < grace && an != 0);

    if (locked != was_locked) {
      was_locked = locked;
      const int64_t age_us = (lr > 0) ? (t - lr) : -1;
      std::fprintf(tr, "{\"t_us\":%lld,\"ev\":\"%s\",\"since_rx_us\":%lld}\n",
                   (long long)t, locked ? "track" : "lost", (long long)age_us);
    }

    if (locked) {
      const int64_t sync_dt = std::max<int64_t>(0, t - org);
      const int64_t hop_dt = master ? sync_dt : (sync_dt + kSlaveHopLeadUs);
      const uint64_t slot = uint64_t(std::max<int64_t>(0, hop_dt)) / kSlotUs;

      if (cur == UINT64_MAX || slot > cur) {
        const uint64_t prev_slot = cur;
        cur = slot;
        cur_ch = slot_ch(cur, chs);
        sent = false;
        slot_tx_count = 0;

        const int64_t rt0 = now_us();
        {
          std::lock_guard<std::mutex> lk(radio_mtx);
          if (radio_active.load(std::memory_order_acquire)) {
            radio->FastRetune(cur_ch, true);
          }
        }
        const uint64_t skipped =
            (prev_slot != UINT64_MAX && cur > prev_slot + 1) ? (cur - prev_slot - 1) : 0;
        std::fprintf(
            tr,
            "{\"t_us\":%lld,\"ev\":\"hop\",\"slot\":%llu,\"ch\":%u,\"rt_us\":%lld,\"skipped_slots\":%llu}\n",
            (long long)t, (unsigned long long)cur, cur_ch, (long long)(now_us() - rt0),
            (unsigned long long)skipped);
      }

      const uint32_t tx_phase_limit = uint32_t(kSlotUs - kTxGuardUs);
      const bool is_hb_slot = ((cur % silent) == 0);
      if (master && !sent && is_hb_slot) {
        const int64_t now_hb = now_us();
        const uint32_t hb_phase = compute_phase(now_hb, org, cur);
        if (hb_phase >= tx_phase_limit) {
          // Fenêtre manquée (boucle bloquée) : on le trace au lieu de sauter en silence.
          sent = true;
          std::fprintf(
              tr, "{\"t_us\":%lld,\"ev\":\"hb_skip\",\"slot\":%llu,\"phase\":%u}\n",
              (long long)now_hb, (unsigned long long)cur, hb_phase);
        } else if (hb_phase >= kHbStartPhaseUs) {
          // Émise après le retune du slave ; la phase réelle est dans le marqueur,
          // donc une balise tardive reste valide.
          sent = true;
          ++hb_seq;
          send_beacon(radio.get(), radio_mtx, my_ta, epoch, cur, hb_phase, hb_seq);
          std::fprintf(
              tr,
              "{\"t_us\":%lld,\"ev\":\"hb\",\"slot\":%llu,\"phase\":%u,\"hb_seq\":%llu}\n",
              (long long)now_hb, (unsigned long long)cur, hb_phase,
              (unsigned long long)hb_seq);
        }
      }

      while (master && slot_tx_count < max_pkts) {
        const int64_t now_tx = now_us();
        const uint32_t cur_phase = compute_phase(now_tx, org, cur);
        if (cur_phase < kTxStartDelayUs || cur_phase >= tx_phase_limit) break;

        bool has_pkt = false;
        {
          std::lock_guard<std::mutex> lk(tx_q_mtx);
          if (!tx_udp_q.empty()) {
            pkt_out = tx_udp_q.front();
            tx_udp_q.pop_front();
            has_pkt = true;
          }
        }
        if (!has_pkt || pkt_out.len == 0) break;

        const uint64_t next_seq = ++stream_seq;
        send_stream_frame(radio.get(), radio_mtx, my_ta, next_seq,
                          pkt_out.data.data(), pkt_out.len);
        pkt_trace.push(PktTraceRec{
            now_us(), PktEvKind::TX_STR, next_seq, cur, pkt_out.len, cur_ch,
            -128, 0, 0});
        ++slot_tx_count;
        std::this_thread::sleep_for(std::chrono::microseconds(kTxPaceUs));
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
    std::this_thread::sleep_for(std::chrono::microseconds(100));
  }

  g_stop.store(true, std::memory_order_release);
  radio_active.store(false, std::memory_order_release);
  {
    std::lock_guard<std::mutex> lk(radio_mtx);
    if (run_rx) radio->StopRxLoop();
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
