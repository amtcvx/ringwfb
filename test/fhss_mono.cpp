/*
g++ -std=c++20 -O3 -march=native fhss_mono.cpp -I../devourer/src ../devourer/build/libdevourer.a $(pkg-config --cflags --libs libusb-1.0) -lpthread -o fhss_mono

./fhss_mono master 5 tx.jsonl
./fhss_mono slave 5 rx.jsonl 

./fhss_mono master 2.4 tx.jsonl
./fhss_mono slave 2.4 rx.jsonl 
*/

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <numeric>
#include <thread>
#include <vector>
#include <libusb.h>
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
constexpr uint64_t kSeed = 0x0123456789abcdefULL, kSlotUs = 12000;
std::atomic<bool> g_stop{false};

struct Marker { uint32_t magic, epoch; uint64_t slot; uint32_t phase, tag; };
static_assert(sizeof(Marker) == 24);

struct TraceRec { int64_t t_us, err_us; uint64_t slot; uint8_t ch, rssi, stbc, sgi; };
struct TraceRing {
  static constexpr size_t N = 1024;
  TraceRec buf[N]{};
  std::atomic<size_t> w{0}, r{0};
  void push(const TraceRec &x) {
    const size_t wi = w.load(std::memory_order_relaxed), next = (wi + 1) % N;
    if (next == r.load(std::memory_order_acquire)) return;
    buf[wi] = x;
    w.store(next, std::memory_order_release);
  }
  void drain(FILE *f) {
    for (size_t ri = r.load(std::memory_order_relaxed);
         ri != w.load(std::memory_order_acquire); ri = (ri + 1) % N) {
      const auto &x = buf[ri];
      std::fprintf(f, "{\"t_us\":%lld,\"ev\":\"rx\",\"slot\":%llu,\"ch\":%u,\"err_us\":%lld,\"rssi\":%u,\"stbc\":%u,\"sgi\":%u}\n",
                   (long long)x.t_us, (unsigned long long)x.slot, x.ch, (long long)x.err_us, x.rssi, x.stbc, x.sgi);
      r.store((ri + 1) % N, std::memory_order_release);
    }
  }
};

int64_t now_us() {
  using namespace std::chrono;
  return duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
}
uint64_t mix64(uint64_t x) {
  x ^= x >> 33; x *= 0xff51afd7ed558ccdULL;
  x ^= x >> 33; x *= 0xc4ceb9fe1a85ec53ULL;
  return x ^ (x >> 33);
}
uint32_t tag_of(const Marker &m) {
  return uint32_t(mix64(kSeed ^ m.slot ^ (uint64_t(m.epoch) << 32) ^ m.phase));
}
uint8_t slot_ch(uint64_t slot, const std::vector<uint8_t> &chs) {
  return chs[size_t(mix64(slot ^ kSeed) % chs.size())];
}
void send_beacon(IRadio *r, const uint8_t ta[6], uint32_t epoch, uint64_t slot, uint32_t phase) {
  static constexpr uint8_t kRtap[] = {0, 0, 10, 0, 0, 0x80, 0, 0, 0x08, 0};
  uint8_t hdr[24] = {0x40, 0, 0, 0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
  std::memcpy(hdr + 10, ta, 6);
  std::memcpy(hdr + 16, ta, 6);
  Marker m{kMagic, epoch, slot, phase, 0};
  m.tag = tag_of(m);
  std::vector<uint8_t> f(kRtap, kRtap + sizeof(kRtap));
  f.insert(f.end(), hdr, hdr + 24);
  auto *p = reinterpret_cast<const uint8_t *>(&m);
  f.insert(f.end(), p, p + sizeof(m));
  r->send_packet(f.data(), f.size());
}
}

int main(int argc, char **argv) {
  std::signal(SIGINT, [](int) { g_stop = true; });
  std::signal(SIGTERM, [](int) { g_stop = true; });
  const bool master = argc > 1 && std::strcmp(argv[1], "master") == 0;
  const bool band24 = argc > 2 && std::strcmp(argv[2], "2.4") == 0;
  if (argc > 2 && !band24 && std::strcmp(argv[2], "5") != 0) return 2;
  FILE *tr = std::fopen(argc > 3 ? argv[3] : "fhss.jsonl", "w");
  if (!tr) return 1;

  const uint8_t my_ta[6] = {0x02, 0x42, 0x75, 0x05, 0xd6, uint8_t(master ? 1 : 2)};
  const uint8_t peer_ta[6] = {0x02, 0x42, 0x75, 0x05, 0xd6, uint8_t(master ? 2 : 1)};
  const std::vector<uint8_t> chs = band24
      ? std::vector<uint8_t>{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14}
      : std::vector<uint8_t>{36, 40, 44, 48, 52, 56, 60, 64, 100, 104, 108, 112,
                             116, 120, 124, 128, 132, 136, 140, 144, 149, 153, 157, 161, 165};
  const std::vector<uint8_t> rv = band24 ? std::vector<uint8_t>{1, 6, 11}
                                         : std::vector<uint8_t>{36, 44, 149, 161};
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
  radio->InitWrite(SelectedChannel{.Channel = rv[0], .ChannelOffset = 0, .ChannelWidth = CHANNEL_WIDTH_20, .Band = 0});
  if (master) radio->SetCcaMode(true);
  radio->SetTxMode(devourer::parse_tx_mode_str("MCS0/20/STBC/SGI"));

  const int64_t grace = int64_t(((band24 ? 4 : 3) * silent + 2) * kSlotUs),
                dwell = int64_t(chs.size() * silent * kSlotUs * 11 / 10);

  std::atomic<int64_t> anchor{0}, last_rx{0};
  std::atomic<uint32_t> peer_ep{0};
  TraceRing rx_trace;
  std::thread pump([ctx] {
    while (!g_stop) { timeval tv{0, 100000}; libusb_handle_events_timeout_completed(ctx, &tv, nullptr); }
  });
  std::thread rx([&] {
    radio->StartRxLoop([&](const Packet &pkt) {
      if (master || pkt.RxAtrib.pkt_rpt_type != RX_PACKET_TYPE::NORMAL_RX ||
          pkt.RxAtrib.crc_err || pkt.RxAtrib.icv_err) return;
      const size_t fcs = pkt.RxAtrib.fcs_present ? 4 : 0;
      if (pkt.Data.size() < 24 + sizeof(Marker) + fcs ||
          std::memcmp(pkt.Data.data() + 10, peer_ta, 6) != 0) return;
      Marker m{};
      std::memcpy(&m, pkt.Data.data() + pkt.Data.size() - fcs - sizeof(Marker), sizeof(m));
      if (m.magic != kMagic || m.phase >= kSlotUs || m.tag != tag_of(m)) return;
      const int64_t t = now_us(), obs = t - m.phase - int64_t(m.slot * kSlotUs);
      int64_t a = anchor.load(std::memory_order_relaxed);
      const uint32_t prev = peer_ep.exchange(m.epoch, std::memory_order_relaxed);
      const bool snap = (a == 0 || prev != m.epoch ||
                         (t - last_rx.load(std::memory_order_relaxed)) >= grace ||
                         std::abs(obs - a) > int64_t(kSlotUs));
      const int64_t err = snap ? 0 : (obs - a);
      a = snap ? obs : a + std::clamp<int64_t>(err, -2000, 2000) / 4;
      anchor.store(a, std::memory_order_relaxed);
      last_rx.store(t, std::memory_order_release);
      rx_trace.push(TraceRec{t, err, m.slot, slot_ch(m.slot, chs), pkt.RxAtrib.rssi[0],
                             pkt.RxAtrib.stbc, pkt.RxAtrib.sgi});
    });
  });

  const int64_t t0 = now_us();
  const uint32_t epoch = uint32_t(t0);
  uint64_t cur = UINT64_MAX;
  bool sent = false, was_locked = false;
  size_t rvi = 0;
  int64_t next_rv = 0, next_flush = t0 + 500000;

  while (!g_stop) {
    rx_trace.drain(tr);
    const int64_t t = now_us(), lr = last_rx.load(std::memory_order_acquire),
                  an = anchor.load(std::memory_order_relaxed);
    const int64_t org = master ? t0 : an;
    const bool locked = master || (lr > 0 && t - lr < grace && t >= an);
    if (locked != was_locked) {
      was_locked = locked;
      std::fprintf(tr, "{\"t_us\":%lld,\"ev\":\"%s\"}\n", (long long)t, locked ? "track" : "lost");
    }
    if (locked) {
      const uint64_t slot = uint64_t(std::max<int64_t>(0, t - org)) / kSlotUs;
      if (cur == UINT64_MAX || slot > cur) {
        cur = slot;
        sent = false;
        const uint8_t ch = slot_ch(cur, chs);
        const int64_t rt0 = now_us();
        radio->FastRetune(ch, true);
        std::fprintf(tr, "{\"t_us\":%lld,\"ev\":\"hop\",\"slot\":%llu,\"ch\":%u,\"rt_us\":%lld}\n",
                     (long long)t, (unsigned long long)cur, ch, (long long)(now_us() - rt0));
      }
      const uint32_t phase = uint32_t(std::clamp<int64_t>(
          now_us() - org - int64_t(cur * kSlotUs), 0, int64_t(kSlotUs - 1)));
      if (master && !sent && (cur % silent) == 0 && phase >= kSlotUs / 3) {
        send_beacon(radio.get(), my_ta, epoch, cur, phase);
        sent = true;
        std::fprintf(tr, "{\"t_us\":%lld,\"ev\":\"hb\",\"slot\":%llu,\"phase\":%u}\n",
                     (long long)now_us(), (unsigned long long)cur, phase);
      }
    } else {
      cur = UINT64_MAX;
      if (t >= next_rv) {
        const uint8_t ch = rv[rvi++ % rv.size()];
        radio->FastRetune(ch, true);
        next_rv = t + dwell;
        std::fprintf(tr, "{\"t_us\":%lld,\"ev\":\"acq\",\"ch\":%u}\n", (long long)t, ch);
      }
    }
    if (t >= next_flush) { std::fflush(tr); next_flush = t + 500000; }
    std::this_thread::sleep_for(std::chrono::microseconds(500));
  }

  g_stop = true;
  radio->StopRxLoop();
  rx.join();
  pump.join();
  rx_trace.drain(tr);
  std::fflush(tr);
  std::fclose(tr);
  radio->Stop();
  radio.reset();
  libusb_release_interface(h, 0);
  libusb_close(h);
  libusb_exit(ctx);
}

