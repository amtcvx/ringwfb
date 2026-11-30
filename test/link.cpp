/*
g++ -O3 -std=c++20 link.cpp ../devourer/build/libdevourer.a -I../devourer/src -I../devourer/hal  $(pkg-config --cflags --libs libusb-1.0) -lpthread -o link

./link master
./link slave
*/
// g++ -O3 -std=c++20 link.cpp ../devourer/build/libdevourer.a -I../devourer/src -I../devourer/hal $(pkg-config --cflags --libs libusb-1.0) -lpthread -o link
// sudo ./link master 5600 5601 5602 5603
// sudo ./link slave  5600 5601 5602 5603
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <arpa/inet.h>
#include <fcntl.h>
#include <libusb-1.0/libusb.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <sys/socket.h>
#include <unistd.h>
#include "RxPacket.h"
#include "WiFiDriver.h"

using namespace std::chrono;
struct Ch { uint8_t n; bool is5g; };
static constexpr std::array<Ch, 12> kPlan{{{149,1},{153,1},{157,1},{161,1},{165,1},{36,1},{40,1},{44,1},{48,1},{6,0},{1,0},{11,0}}};
enum Type : uint8_t { VIDEO = 1, TELEM = 2, HB = 3, REQ = 4, ACK = 5, SYNC = 6 };
constexpr uint32_t kMagic = 0x44564C4B;
constexpr uint16_t kMaxPayload = 1400;

#pragma pack(push, 1)
struct Rtap { uint8_t ver=0, pad=0; uint16_t len=12; uint32_t pres=(1u<<19); uint8_t known=0x07, flags=0, mcs=0, pad2=0; };
struct Dot11 { uint16_t fc=0x0008, dur=0; uint8_t a1[6]={0xFF,0xFF,0xFF,0xFF,0xFF,0xFF}, a2[6]={2,1,2,3,4,5}, a3[6]={2,9,8,7,6,5}; uint16_t seq=0; };
struct Pkt { uint32_t magic=kMagic; uint8_t id, type, target, fb_rssi, fb_snr, fb_loss; uint32_t seq; uint16_t len; };
#pragma pack(pop)

constexpr size_t kHdrOffset = sizeof(Rtap) + sizeof(Dot11) + sizeof(Pkt);
inline int64_t now_ms() { return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count(); }
inline void set_rt(int p) { sched_param s{p}; pthread_setschedparam(pthread_self(), SCHED_RR, &s); }

struct ChStat { float score = 100.0f, avg_snr = 25.0f; uint32_t hits = 0; int64_t ban_until = 0; };
struct DedupWin {
    uint32_t head = 0; uint64_t mask = 0;
    bool is_dup(uint32_t seq) noexcept {
        if (!seq) return false;
        if (seq > head) { uint32_t s = seq - head; mask = (s >= 64) ? 1ULL : ((mask << s) | 1ULL); head = seq; return false; }
        uint32_t d = head - seq;
        if (d >= 64 || (mask & (1ULL << d))) return true;
        mask |= (1ULL << d); return false;
    }
    void reset() noexcept { head = 0; mask = 0; }
};

struct Ctx {
    std::unique_ptr<IRadio> radio;
    uint8_t id = 1;
    int vid_fd = -1, tel_fd = -1;
    sockaddr_in vid_sink{}, tel_sink{};
    std::mutex mtx, cv_mtx, stat_mtx;
    std::condition_variable cv;
    std::array<ChStat, 12> stats{};
    DedupWin vid_dedup, tel_dedup;
    std::atomic<size_t> idx{0}, rx_hint{36};
    std::atomic<bool> run{true}, ack{false}, busy{false}, ssr_vid{false}, scanning{false};
    std::atomic<uint8_t> req_ch{0}, mcs{2}, l_rssi{50}, l_snr{25}, l_loss{0}, p_rssi{50}, p_snr{25}, p_loss{0};
    std::atomic<uint32_t> tx_vid_seq{0}, tx_tel_seq{0}, last_seq{0};
    std::atomic<uint64_t> ok{0}, bad{0}, gaps{0};
    std::atomic<int64_t> seen{0}, switched{0};
} g;

bool sleep_abort(int ms) {
    std::unique_lock lk(g.cv_mtx);
    return !g.cv.wait_for(lk, milliseconds(ms), [] { return !g.run.load(std::memory_order_relaxed); });
}

size_t ch_idx(uint8_t c) { for (size_t i = 0; i < kPlan.size(); ++i) if (kPlan[i].n == c) return i; return 0; }

size_t best_channel(size_t ex = SIZE_MAX) {
    std::lock_guard lk(g.stat_mtx);
    int64_t now = now_ms(); size_t best = (ex == 0) ? 1 : 0; float best_v = -1e9f;
    for (size_t i = 0; i < kPlan.size(); ++i) {
        if (i == ex) continue;
        float v = g.stats[i].score + g.stats[i].avg_snr * 0.25f - (now < g.stats[i].ban_until ? 200.0f : 0.0f);
        if (v > best_v) { best_v = v; best = i; }
    }
    return best;
}

void tune(size_t next) {
    bool cross;
    {
        std::lock_guard lk(g.mtx);
        if (!g.run) return;
        cross = kPlan[g.idx.load(std::memory_order_relaxed)].is5g != kPlan[next].is5g;
        g.idx.store(next, std::memory_order_relaxed);
        g.radio->FastRetune(kPlan[next].n, true);
    }
    sleep_abort(cross ? 120 : 12);
}

void tx_zc(uint8_t* buf, Type t, uint8_t tgt = 0, uint16_t pl = 0, int copies = 1) {
    if (!g.run) return;
    Rtap r; Dot11 h;
    if (t == VIDEO) { r.mcs = g.mcs.load(std::memory_order_relaxed); if (r.mcs >= 2) r.flags |= 0x04; }
    uint32_t seq = (t == VIDEO) ? g.tx_vid_seq.fetch_add(1, std::memory_order_relaxed) + 1 :
                   (t == TELEM) ? g.tx_tel_seq.fetch_add(1, std::memory_order_relaxed) + 1 : 0u;
    Pkt p{kMagic, g.id, t, tgt, g.l_rssi.load(std::memory_order_relaxed), g.l_snr.load(std::memory_order_relaxed), g.l_loss.load(std::memory_order_relaxed), seq, pl};
    std::memcpy(buf, &r, sizeof(r)); std::memcpy(buf + sizeof(r), &h, sizeof(h)); std::memcpy(buf + sizeof(r) + sizeof(h), &p, sizeof(p));
    std::lock_guard lk(g.mtx);
    for (int c = 0; c < copies; ++c) g.radio->send_packet(buf, kHdrOffset + pl);
}

void tx_ctrl(Type t, uint8_t tgt = 0) { alignas(64) thread_local uint8_t b[kHdrOffset]; tx_zc(b, t, tgt, 0, 1); }

void on_rx(const Packet& pkt) {
    if (!g.run || pkt.RxAtrib.pkt_rpt_type != RX_PACKET_TYPE::NORMAL_RX) return;
    if (g.scanning.load(std::memory_order_relaxed)) {
        std::lock_guard lk(g.stat_mtx);
        g.stats[g.idx.load(std::memory_order_relaxed)].hits++;
        return;
    }
    size_t len = pkt.Data.size() - (pkt.RxAtrib.fcs_present && pkt.Data.size() >= 4 ? 4 : 0);
    if (pkt.RxAtrib.crc_err || pkt.RxAtrib.icv_err || len < sizeof(Pkt)) { g.bad.fetch_add(1, std::memory_order_relaxed); return; }

    const uint8_t* raw = pkt.Data.data();
    size_t off = SIZE_MAX, hint = g.rx_hint.load(std::memory_order_relaxed);
    if (hint + sizeof(Pkt) <= len) { uint32_t m; std::memcpy(&m, raw + hint, 4); if (m == kMagic) off = hint; }
    if (off == SIZE_MAX) {
        for (size_t i = 0; i + sizeof(Pkt) <= len && i <= 64; ++i) {
            uint32_t m; std::memcpy(&m, raw + i, 4);
            if (m == kMagic) { off = i; g.rx_hint.store(i, std::memory_order_relaxed); break; }
        }
    }
    if (off == SIZE_MAX) { g.bad.fetch_add(1, std::memory_order_relaxed); return; }

    Pkt hdr; std::memcpy(&hdr, raw + off, sizeof(Pkt));
    if (hdr.id == g.id) return;

    g.ok.fetch_add(1, std::memory_order_relaxed);
    g.seen.store(now_ms(), std::memory_order_relaxed);
    if (pkt.RxAtrib.physt) {
        g.l_rssi.store(std::max(pkt.RxAtrib.rssi[0], pkt.RxAtrib.rssi[1]), std::memory_order_relaxed);
        g.l_snr.store(static_cast<uint8_t>(std::max<int8_t>(0, std::max(pkt.RxAtrib.snr[0], pkt.RxAtrib.snr[1]))), std::memory_order_relaxed);
    }
    g.p_rssi.store(hdr.fb_rssi, std::memory_order_relaxed);
    g.p_snr.store(hdr.fb_snr, std::memory_order_relaxed);
    g.p_loss.store(hdr.fb_loss, std::memory_order_relaxed);

    const uint8_t* pl = raw + off + sizeof(Pkt);
    if (hdr.type == VIDEO) {
        if (g.vid_dedup.is_dup(hdr.seq)) return;
        if (hdr.seq) if (uint32_t prev = g.last_seq.exchange(hdr.seq, std::memory_order_relaxed); prev && hdr.seq > prev + 1) g.gaps.fetch_add(hdr.seq - prev - 1, std::memory_order_relaxed);
        if (hdr.len && off + sizeof(Pkt) + hdr.len <= len) sendto(g.vid_fd, pl, hdr.len, MSG_DONTWAIT, reinterpret_cast<sockaddr*>(&g.vid_sink), sizeof(g.vid_sink));
    } else if (hdr.type == TELEM) {
        if (g.tel_dedup.is_dup(hdr.seq)) return;
        if (hdr.len && off + sizeof(Pkt) + hdr.len <= len) sendto(g.tel_fd, pl, hdr.len, MSG_DONTWAIT, reinterpret_cast<sockaddr*>(&g.tel_sink), sizeof(g.tel_sink));
    } else if (hdr.type == REQ) g.req_ch.store(hdr.target, std::memory_order_relaxed);
    else if (hdr.type == ACK) g.ack.store(true, std::memory_order_relaxed);
}

void scan_noise() {
    g.busy = true; g.scanning = true;
    for (size_t i = 0; i < kPlan.size() && g.run; ++i) { tune(i); sleep_abort(15); }
    g.scanning = false;
    std::lock_guard lk(g.stat_mtx);
    std::fprintf(stderr, "[SCAN] ");
    for (size_t i = 0; i < kPlan.size(); ++i) {
        g.stats[i].score = std::max(10.0f, (kPlan[i].is5g ? 100.0f : 85.0f) - std::min(60.0f, g.stats[i].hits * 4.0f));
        std::fprintf(stderr, "ch%u=%.0f ", kPlan[i].n, g.stats[i].score);
    }
    std::fprintf(stderr, "\n");
    g.busy = false;
}

void migrate(size_t next, bool init, bool blind = false) {
    g.busy = true; size_t old = g.idx.load();
    g.mcs = kPlan[next].is5g ? 1 : 0; uint8_t tgt = kPlan[next].n;
    if (init) {
        g.ack = false;
        for (int i = 0; i < 4 && !g.ack && g.run; ++i) {
            if (g.req_ch) { g.busy = false; return; }
            tx_ctrl(REQ, tgt); if (!sleep_abort(2)) break;
        }
        if (!g.ack && !blind) { g.busy = false; return; }
    } else {
        for (int i = 0; i < 4 && g.run; ++i) { tx_ctrl(ACK, tgt); if (!sleep_abort(2)) break; }
    }
    if (!g.run) { g.busy = false; return; }
    std::fprintf(stderr, "[HOP] %u->%u(%s,sc=%.0f)\n", kPlan[old].n, tgt, blind && !g.ack ? "BLIND" : "SYNC", g.stats[next].score);
    tune(next);
    uint64_t base = g.ok;
    for (int64_t end = now_ms() + (kPlan[old].is5g != kPlan[next].is5g ? 180 : 90); now_ms() < end && g.run; sleep_abort(4)) {
        tx_ctrl(HB, tgt);
        if (g.ok > base) { g.seen = g.switched = now_ms(); g.busy = false; return; }
    }
    if (blind) { g.switched = now_ms(); g.busy = false; return; }
    if (g.run) tune(old);
    g.busy = false;
}

void recover() {
    g.busy = true; g.mcs = 0; g.last_seq = 0; g.vid_dedup.reset(); g.tel_dedup.reset();
    std::array<size_t, 4> anchors{0, 5, 9, 10};
    {
        std::lock_guard lk(g.stat_mtx);
        int64_t now = now_ms(); std::array<size_t, 12> ord{0,1,2,3,4,5,6,7,8,9,10,11};
        std::sort(ord.begin(), ord.end(), [&](size_t a, size_t b) {
            return (g.stats[a].score - (now < g.stats[a].ban_until ? 200.0f : 0.0f)) >
                   (g.stats[b].score - (now < g.stats[b].ban_until ? 200.0f : 0.0f));
        });
        anchors = {ord[0], ord[1], ord[2], 9};
    }
    for (size_t s = 0; g.run; ++s) {
      size_t idx = anchors[s % 4]; tune(idx); uint64_t base = g.ok;
      for (int64_t end = now_ms() + (g.id == 1 ? 250 : 1050); now_ms() < end && g.run; sleep_abort(8)) {
        tx_ctrl(SYNC, kPlan[idx].n);
        if (g.ok > base) { g.seen = g.switched = now_ms(); g.busy = false; return; }
      }
    }
    g.busy = false;
}

void ctrl_thread() {
  set_rt(40);
  uint64_t pok = 0, pbad = 0, pgap = 0; int tick = 0;
  while (g.run) {
    size_t cur = g.idx.load(std::memory_order_relaxed);
    if (++tick % 20 == 1) {
      float sc; { std::lock_guard lk(g.stat_mtx); sc = g.stats[cur].score; }
      std::fprintf(stderr, "[LINK] ch=%u(%s) sc=%.0f ok=%lu bad=%lu gap=%lu ssr=%d rssi=%u snr=%u mcs=%u\n",
        kPlan[cur].n, kPlan[cur].is5g?"5G":"3.4G", sc, g.ok.load(), g.bad.load(), g.gaps.load(), g.ssr_vid.load(), g.l_rssi.load(), g.l_snr.load(), g.mcs.load());
    }
    if (!sleep_abort(30)) break;
    if (uint8_t r = g.req_ch.exchange(0); r && r != kPlan[cur].n) { migrate(ch_idx(r), false, false); continue; }
    tx_ctrl(HB);
    int64_t now = now_ms(), silence = now - g.seen.load(std::memory_order_relaxed);
    if (silence > 1200) { recover(); continue; }
    uint64_t dok = g.ok - pok, dbad = g.bad - pbad, dgap = g.gaps - pgap;
    pok = g.ok; pbad = g.bad; pgap = g.gaps;
    g.l_loss = (dok + dgap) ? static_cast<uint8_t>((dgap * 100) / (dok + dgap)) : 0;
    uint8_t min_m = kPlan[cur].is5g ? 1 : 0, m = g.mcs, pr = g.p_rssi, ps = g.p_snr, pl = g.p_loss;
    g.mcs = (pl > 12 || pr < 25 || ps < 10) ? min_m : (pl > 4 || pr < 35 || ps < 16) ? (m > min_m ? m - 1 : min_m) : (pl == 0 && pr > 55 && ps > 22 && m < 4) ? m + 1 : m;
    g.ssr_vid.store(pl > 2 || pr < 40 || ps < 16 || g.mcs.load() <= 1, std::memory_order_relaxed);
    bool jammed = (dok == 0 && (dbad > 15 || silence > 250)) || (dbad > 25 && g.l_snr < 8);
    bool degraded = (dgap >= 4 && dgap * 4 > dok + dgap);
    {
      std::lock_guard lk(g.stat_mtx);
      float max_sc = kPlan[cur].is5g ? 100.0f : 85.0f;
      if (jammed) { g.stats[cur].score = std::max(0.0f, g.stats[cur].score - 70.0f); g.stats[cur].ban_until = now + 15000; }
      else if (degraded) { g.stats[cur].score = std::max(0.0f, g.stats[cur].score - 12.0f); }
      else if (dok > 0) {
        g.stats[cur].avg_snr = g.stats[cur].avg_snr * 0.85f + std::min(g.l_snr.load(), ps) * 0.15f;
        g.stats[cur].score += (std::min(max_sc, 50.0f + g.stats[cur].avg_snr * 1.8f - dbad * 0.5f) - g.stats[cur].score) * 0.1f;
      }
      for (size_t i = 0; i < kPlan.size(); ++i)
        if (i != cur && now > g.stats[i].ban_until) g.stats[i].score = std::min(kPlan[i].is5g ? 95.0f : 80.0f, g.stats[i].score + 0.03f);
    }
    if (now - g.switched > 400 && (jammed || degraded)) migrate(best_channel(cur), true, jammed);
  }
}

int mk_udp(uint16_t p, int rcvbuf) {
  int fd = socket(AF_INET, SOCK_DGRAM, 0);
  if (fd < 0) return -1;
  setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
  fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
  sockaddr_in b{AF_INET, htons(p), {htonl(INADDR_LOOPBACK)}, {}};
  if (bind(fd, reinterpret_cast<sockaddr*>(&b), sizeof(b)) < 0) { close(fd); return -1; }
  return fd;
}

int main(int argc, char** argv) {

  auto stop = [](int) { g.run = false; g.cv.notify_all(); };
  std::signal(SIGINT, stop); std::signal(SIGTERM, stop);
  g.id = (argc > 1 && std::string(argv[1]) == "master") ? 1 : 2;
  if ((g.vid_fd = mk_udp(argc > 2 ? std::stoi(argv[2]) : 5600, 16384)) < 0) return 1;
  if ((g.tel_fd = mk_udp(argc > 4 ? std::stoi(argv[3]) : 5602, 8192)) < 0) return 1;
  g.vid_sink = {AF_INET, htons(argc > 3 ? std::stoi(argv[4]) : 5601), {htonl(INADDR_LOOPBACK)}, {}};
  g.tel_sink = {AF_INET, htons(argc > 5 ? std::stoi(argv[5]) : 5603), {htonl(INADDR_LOOPBACK)}, {}};
  libusb_context* ctx = nullptr; libusb_init(&ctx);
  libusb_device** list = nullptr; ssize_t n = libusb_get_device_list(ctx, &list);
  libusb_device_handle* h = nullptr;
  for (ssize_t i = 0; i < n; ++i) {
    libusb_device_descriptor d{};
    if (!libusb_get_device_descriptor(list[i], &d) && d.idVendor == 0x0b05 && d.idProduct == 0x17d2 && !libusb_open(list[i], &h)) {
      libusb_set_auto_detach_kernel_driver(h, 1);
      if (!libusb_claim_interface(h, 0)) break;
      libusb_close(h); h = nullptr;
    }
  }
  libusb_free_device_list(list, 1);
  if (!h) return 1;
  auto log = std::make_shared<Logger>(); log->set_level(Logger::Level::Warn);
  WiFiDriver drv(log);
  if (!(g.radio = drv.CreateRadio(h, ctx))) return 1;
  g.radio->InitWrite(SelectedChannel{149, 0, CHANNEL_WIDTH_20});
  set_rt(50);
  std::thread rx_thr([] { set_rt(50); g.radio->StartRxLoop(on_rx); });
  scan_noise();
  tune(best_channel());
  g.seen = now_ms() + 3000; g.switched = now_ms() - 10000;
  std::thread ctrl_thr(ctrl_thread);
  alignas(64) uint8_t buf[kHdrOffset + kMaxPayload];
  pollfd pfds[2] = {{g.tel_fd, POLLIN, 0}, {g.vid_fd, POLLIN, 0}};
  while (g.run) {
    if (poll(pfds, 2, 100) <= 0) continue;
    if (pfds[0].revents & POLLIN)
    for (ssize_t r; (r = recv(g.tel_fd, buf + kHdrOffset, kMaxPayload, 0)) > 0;)
      if (!g.busy.load(std::memory_order_relaxed)) tx_zc(buf, TELEM, 0, r, 2);
    if (pfds[1].revents & POLLIN)
      for (ssize_t r; (r = recv(g.vid_fd, buf + kHdrOffset, kMaxPayload, 0)) > 0;) {
        if (!g.busy.load(std::memory_order_relaxed)) tx_zc(buf, VIDEO, 0, r, g.ssr_vid.load(std::memory_order_relaxed) ? 2 : 1);
        if (recv(g.tel_fd, buf + kHdrOffset, kMaxPayload, MSG_PEEK) > 0) break;
      }
  }
  g.radio->StopRxLoop(); rx_thr.join(); ctrl_thr.join(); g.radio.reset();
  close(g.vid_fd); close(g.tel_fd); libusb_release_interface(h, 0); libusb_close(h); libusb_exit(ctx);
}
