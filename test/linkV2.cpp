/*
g++ -O3 -march=native -std=c++20 link.cpp ../devourer/build/libdevourer.a -I../devourer/src -I../devourer/hal $(pkg-config --cflags --libs libusb-1.0) -lpthread -o link

./link master
./link slave
*/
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
struct Rtap {
    uint8_t ver = 0, pad = 0;
    uint16_t len = 12;
    uint32_t pres = (1u << 19);
    uint8_t known = 0x07, flags = 0, mcs = 0, pad2 = 0;
};
struct Dot11 {
    uint16_t fc = 0x0008, dur = 0;
    std::array<uint8_t, 6> a1{0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    std::array<uint8_t, 6> a2{2, 1, 2, 3, 4, 5};
    std::array<uint8_t, 6> a3{2, 9, 8, 7, 6, 5};
    uint16_t seq = 0;
};
struct Pkt {
    uint32_t magic = kMagic;
    uint8_t id, type, target, fb_rssi, fb_snr, fb_loss;
    uint16_t fb_bad_mask;
    uint32_t seq;
    uint16_t len;
};
#pragma pack(pop)

constexpr size_t kRtapOff = 0;
constexpr size_t kDot11Off = sizeof(Rtap);
constexpr size_t kPktOff = sizeof(Rtap) + sizeof(Dot11);
constexpr size_t kHdrOffset = kPktOff + sizeof(Pkt);

inline int64_t now_ms() noexcept {
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

inline void set_rt(int p) noexcept {
    sched_param s{p};
    pthread_setschedparam(pthread_self(), SCHED_RR, &s);
}

struct ChStat {
    std::atomic<int32_t> score{1000};
    std::atomic<int32_t> avg_snr{250};
    std::atomic<uint32_t> hits{0};
    std::atomic<uint32_t> bad_hits{0};
    std::atomic<uint32_t> rssi_sum{0};
    std::atomic<uint8_t> ban_level{0};
    std::atomic<int64_t> ban_until{0};
};

struct DedupWin {
    uint32_t head = 0;
    uint64_t mask = 0;
    inline bool is_dup(uint32_t seq) noexcept {
        if (!seq) return false;
        if (seq > head) {
            uint32_t s = seq - head;
            mask = (s >= 64) ? 1ULL : ((mask << s) | 1ULL);
            head = seq;
            return false;
        }
        uint32_t d = head - seq;
        if (d >= 64 || (mask & (1ULL << d))) return true;
        mask |= (1ULL << d);
        return false;
    }
    void reset() noexcept { head = 0; mask = 0; }
};

struct Ctx {
    std::unique_ptr<IRadio> radio;
    uint8_t id = 1;
    int vid_fd = -1, tel_fd = -1;
    sockaddr_in vid_sink{}, tel_sink{};
    std::mutex mtx, cv_mtx;
    std::condition_variable cv;
    std::array<ChStat, 12> stats{};
    DedupWin vid_dedup, tel_dedup;
    std::atomic<size_t> idx{0}, rx_hint{kPktOff};
    std::atomic<bool> run{true}, ack{false}, busy{false}, ssr_vid{false}, scanning{false};
    std::atomic<uint8_t> req_ch{0}, mcs{2}, l_rssi{50}, l_snr{25}, l_loss{0}, p_rssi{50}, p_snr{25}, p_loss{0};
    std::atomic<uint16_t> l_bad_mask{0}, p_bad_mask{0}, dot11_seq{0};
    std::atomic<uint32_t> tx_vid_seq{0}, tx_tel_seq{0}, last_seq{0};
    std::atomic<uint64_t> ok{0}, bad{0}, gaps{0};
    std::atomic<int64_t> seen{0}, switched{0};
} g;
inline void init_tx_buf(uint8_t* buf) noexcept {
    Rtap r; Dot11 h;
    std::memcpy(buf + kRtapOff, &r, sizeof(r));
    std::memcpy(buf + kDot11Off, &h, sizeof(h));
}

bool sleep_abort(int ms) {
    std::unique_lock lk(g.cv_mtx);
    return !g.cv.wait_for(lk, milliseconds(ms), [] { return !g.run.load(std::memory_order_relaxed); });
}

size_t ch_idx(uint8_t c) noexcept {
    for (size_t i = 0; i < kPlan.size(); ++i) if (kPlan.at(i).n == c) return i;
    return 0;
}

int32_t eval_channel_score(size_t i, int64_t now, bool cur_5g, uint16_t peer_mask) noexcept {
    int32_t sc = g.stats.at(i).score.load(std::memory_order_relaxed);
    int32_t snr = g.stats.at(i).avg_snr.load(std::memory_order_relaxed);
    int64_t ban = g.stats.at(i).ban_until.load(std::memory_order_relaxed);

    int32_t peer_pen = (peer_mask & (1u << i)) ? 300 : 0;
    int32_t band_pen = (cur_5g && !kPlan.at(i).is5g) ? 150 : 0;
    int32_t ban_pen = (now < ban) ? 2500 : 0;

    return sc + (snr >> 2) - peer_pen - band_pen - ban_pen;
}

size_t best_channel(size_t ex = SIZE_MAX) noexcept {
    int64_t now = now_ms();
    size_t cur = g.idx.load(std::memory_order_relaxed);
    bool cur_5g = kPlan.at(cur).is5g;
    uint16_t peer_mask = g.p_bad_mask.load(std::memory_order_relaxed);

    size_t best = (ex == 0) ? 1 : 0;
    int32_t best_v = -1000000;

    if (ex != cur) {
        best = cur;
        best_v = eval_channel_score(cur, now, cur_5g, peer_mask) + 150;
    }

    for (size_t i = 0; i < kPlan.size(); ++i) {
        if (i == ex || i == cur) continue;
        int32_t v = eval_channel_score(i, now, cur_5g, peer_mask);
        if (v > best_v) {
            best_v = v;
            best = i;
        }
    }
    return best;
}

void tune(size_t next) {
    bool cross;
    {
        std::lock_guard lk(g.mtx);
        if (!g.run.load(std::memory_order_relaxed)) return;
        cross = kPlan.at(g.idx.load(std::memory_order_relaxed)).is5g != kPlan.at(next).is5g;
        g.idx.store(next, std::memory_order_relaxed);
        g.radio->FastRetune(kPlan.at(next).n, true);
    }
    sleep_abort(cross ? 45 : 5);
}

void tx_zc(uint8_t* buf, Type t, uint8_t tgt = 0, uint16_t pl = 0, int copies = 1) {
    if (!g.run.load(std::memory_order_relaxed)) return;

    std::unique_lock lk(g.mtx, std::defer_lock);
    if (t == VIDEO) {
        if (!lk.try_lock()) return;
    } else {
        lk.lock();
    }

    auto* r = reinterpret_cast<Rtap*>(buf + kRtapOff);
    if (t == VIDEO) {
        uint8_t m = g.mcs.load(std::memory_order_relaxed);
        r->mcs = m;
        r->flags = (m >= 2) ? 0x04 : 0x00;
    } else {
        r->mcs = 0;
        r->flags = 0x00;
    }

    auto* h = reinterpret_cast<Dot11*>(buf + kDot11Off);
    uint16_t dseq = g.dot11_seq.fetch_add(1, std::memory_order_relaxed);
    h->seq = static_cast<uint16_t>((dseq & 0x0FFF) << 4);

    uint32_t seq = (t == VIDEO) ? g.tx_vid_seq.fetch_add(1, std::memory_order_relaxed) + 1 :
                   (t == TELEM) ? g.tx_tel_seq.fetch_add(1, std::memory_order_relaxed) + 1 : 0u;

    auto* p = reinterpret_cast<Pkt*>(buf + kPktOff);
    p->magic = kMagic;
    p->id = g.id;
    p->type = t;
    p->target = tgt;
    p->fb_rssi = g.l_rssi.load(std::memory_order_relaxed);
    p->fb_snr = g.l_snr.load(std::memory_order_relaxed);
    p->fb_loss = g.l_loss.load(std::memory_order_relaxed);
    p->fb_bad_mask = g.l_bad_mask.load(std::memory_order_relaxed);
    p->seq = seq;
    p->len = pl;

    const size_t total_len = kHdrOffset + pl;
    for (int c = 0; c < copies; ++c) {
        g.radio->send_packet(buf, total_len);
    }
}

void tx_ctrl(Type t, uint8_t tgt = 0) {
    alignas(64) thread_local std::array<uint8_t, kHdrOffset> b;
    thread_local bool init = false;
    if (!init) { init_tx_buf(b.data()); init = true; }
    tx_zc(b.data(), t, tgt, 0, 1);
}
void on_rx(const Packet& pkt) {
    if (!g.run.load(std::memory_order_relaxed) || pkt.RxAtrib.pkt_rpt_type != RX_PACKET_TYPE::NORMAL_RX) return;

    if (g.scanning.load(std::memory_order_relaxed)) {
        size_t c_idx = g.idx.load(std::memory_order_relaxed);
        auto& st = g.stats.at(c_idx);
        if (pkt.RxAtrib.crc_err || pkt.RxAtrib.icv_err) {
            st.bad_hits.fetch_add(1, std::memory_order_relaxed);
        } else {
            st.hits.fetch_add(1, std::memory_order_relaxed);
        }
        if (pkt.RxAtrib.physt) {
            uint8_t r0 = *pkt.RxAtrib.rssi;
            uint8_t r1 = *(pkt.RxAtrib.rssi + 1);
            st.rssi_sum.fetch_add(std::max(r0, r1), std::memory_order_relaxed);
        }
        return;
    }

    size_t len = pkt.Data.size() - (pkt.RxAtrib.fcs_present && pkt.Data.size() >= 4 ? 4 : 0);
    if (pkt.RxAtrib.crc_err || pkt.RxAtrib.icv_err || len < sizeof(Pkt)) {
        g.bad.fetch_add(1, std::memory_order_relaxed);
        return;
    }

    const uint8_t* raw = pkt.Data.data();
    size_t off = SIZE_MAX, hint = g.rx_hint.load(std::memory_order_relaxed);
    if (hint + sizeof(Pkt) <= len) {
        uint32_t m; std::memcpy(&m, raw + hint, 4);
        if (m == kMagic) off = hint;
    }
    if (off == SIZE_MAX) {
        for (size_t i = 0; i + sizeof(Pkt) <= len && i <= 64; ++i) {
            uint32_t m; std::memcpy(&m, raw + i, 4);
            if (m == kMagic) { off = i; g.rx_hint.store(i, std::memory_order_relaxed); break; }
        }
    }
    if (off == SIZE_MAX) {
        g.bad.fetch_add(1, std::memory_order_relaxed);
        return;
    }

    const auto* hdr = reinterpret_cast<const Pkt*>(raw + off);
    if (hdr->id == g.id) return;

    g.ok.fetch_add(1, std::memory_order_relaxed);
    g.seen.store(now_ms(), std::memory_order_relaxed);

    if (pkt.RxAtrib.physt) {
        const uint8_t r0 = *pkt.RxAtrib.rssi;
        const uint8_t r1 = *(pkt.RxAtrib.rssi + 1);
        const int8_t s0 = *pkt.RxAtrib.snr;
        const int8_t s1 = *(pkt.RxAtrib.snr + 1);
        g.l_rssi.store(std::max(r0, r1), std::memory_order_relaxed);
        g.l_snr.store(static_cast<uint8_t>(std::max<int8_t>(0, std::max(s0, s1))), std::memory_order_relaxed);
    }
    g.p_rssi.store(hdr->fb_rssi, std::memory_order_relaxed);
    g.p_snr.store(hdr->fb_snr, std::memory_order_relaxed);
    g.p_loss.store(hdr->fb_loss, std::memory_order_relaxed);
    g.p_bad_mask.store(hdr->fb_bad_mask, std::memory_order_relaxed);

    const uint8_t* pl = raw + off + sizeof(Pkt);
    if (hdr->type == VIDEO) {
        if (g.vid_dedup.is_dup(hdr->seq)) return;
        if (hdr->seq) {
            uint32_t prev = g.last_seq.exchange(hdr->seq, std::memory_order_relaxed);
            if (prev && hdr->seq > prev + 1) g.gaps.fetch_add(hdr->seq - prev - 1, std::memory_order_relaxed);
        }
        if (hdr->len && off + sizeof(Pkt) + hdr->len <= len) {
            sendto(g.vid_fd, pl, hdr->len, MSG_DONTWAIT, reinterpret_cast<sockaddr*>(&g.vid_sink), sizeof(g.vid_sink));
        }
    } else if (hdr->type == TELEM) {
        if (g.tel_dedup.is_dup(hdr->seq)) return;
        if (hdr->len && off + sizeof(Pkt) + hdr->len <= len) {
            sendto(g.tel_fd, pl, hdr->len, MSG_DONTWAIT, reinterpret_cast<sockaddr*>(&g.tel_sink), sizeof(g.tel_sink));
        }
    } else if (hdr->type == REQ) {
        g.req_ch.store(hdr->target, std::memory_order_relaxed);
    } else if (hdr->type == ACK) {
        g.ack.store(true, std::memory_order_relaxed);
    }
}

void scan_noise() {
    g.busy = true;
    for (size_t i = 0; i < kPlan.size(); ++i) {
        g.stats.at(i).hits.store(0, std::memory_order_relaxed);
        g.stats.at(i).bad_hits.store(0, std::memory_order_relaxed);
        g.stats.at(i).rssi_sum.store(0, std::memory_order_relaxed);
    }

    g.scanning = true;
    for (size_t i = 0; i < kPlan.size() && g.run; ++i) {
        tune(i);
        sleep_abort(20);
    }
    g.scanning = false;

    std::fprintf(stderr, "[SCAN] ");
    uint16_t bad_mask = 0;
    for (size_t i = 0; i < kPlan.size(); ++i) {
        uint32_t ok_h = g.stats.at(i).hits.load(std::memory_order_relaxed);
        uint32_t bad_h = g.stats.at(i).bad_hits.load(std::memory_order_relaxed);
        uint32_t total_h = ok_h + bad_h;
        uint32_t avg_rssi = total_h ? (g.stats.at(i).rssi_sum.load(std::memory_order_relaxed) / total_h) : 0;

        int32_t base = kPlan.at(i).is5g ? 1000 : 850;
        int32_t pen_traffic = std::min<int32_t>(550, static_cast<int32_t>(ok_h * 35 + bad_h * 75));
        int32_t pen_energy = (avg_rssi > 25) ? std::min<int32_t>(300, static_cast<int32_t>((avg_rssi - 25) * 8)) : 0;

        int32_t sc = std::max<int32_t>(100, base - pen_traffic - pen_energy);
        g.stats.at(i).score.store(sc, std::memory_order_relaxed);
        if (sc < 450) bad_mask |= (1u << i);

        std::fprintf(stderr, "ch%u=%d(ok:%u,err:%u,r:%u) ", kPlan.at(i).n, sc / 10, ok_h, bad_h, avg_rssi);
    }
    g.l_bad_mask.store(bad_mask, std::memory_order_relaxed);
    std::fprintf(stderr, "\n");
    g.busy = false;
}

void migrate(size_t next, bool init, bool blind = false) {
    g.busy = true;
    size_t old = g.idx.load(std::memory_order_relaxed);
    g.mcs = kPlan.at(next).is5g ? 1 : 0;
    uint8_t tgt = kPlan.at(next).n;

    if (init) {
        g.ack = false;
        for (int i = 0; i < 4 && !g.ack && g.run; ++i) {
            if (g.req_ch.load(std::memory_order_relaxed)) { g.busy = false; return; }
            tx_ctrl(REQ, tgt);
            if (!sleep_abort(2)) break;
        }
        if (!g.ack && !blind) { g.busy = false; return; }
    } else {
        for (int i = 0; i < 4 && g.run; ++i) {
            tx_ctrl(ACK, tgt);
            if (!sleep_abort(2)) break;
        }
    }

    if (!g.run) { g.busy = false; return; }
    int32_t next_sc = g.stats.at(next).score.load(std::memory_order_relaxed) / 10;
    std::fprintf(stderr, "[HOP] %u->%u(%s,sc=%d)\n", kPlan.at(old).n, tgt, blind && !g.ack ? "BLIND" : "SYNC", next_sc);
    tune(next);

    uint64_t base = g.ok.load(std::memory_order_relaxed);
    int wait_ms = (kPlan.at(old).is5g != kPlan.at(next).is5g) ? 100 : 50;
    for (int64_t end = now_ms() + wait_ms; now_ms() < end && g.run; sleep_abort(3)) {
        tx_ctrl(HB, tgt);
        if (g.ok.load(std::memory_order_relaxed) > base) {
            g.seen = g.switched = now_ms();
            g.busy = false;
            return;
        }
    }
    if (blind) { g.switched = now_ms(); g.busy = false; return; }
    if (g.run) tune(old);
    g.busy = false;
}
void recover() {
    g.busy = true;
    g.mcs = 0;
    g.last_seq = 0;
    g.vid_dedup.reset();
    g.tel_dedup.reset();

    int64_t now = now_ms();
    uint16_t peer_mask = g.p_bad_mask.load(std::memory_order_relaxed);
    std::array<size_t, 12> ord{0,1,2,3,4,5,6,7,8,9,10,11};
    std::sort(ord.begin(), ord.end(), [&](size_t a, size_t b) {
        int32_t va = eval_channel_score(a, now, false, peer_mask);
        int32_t vb = eval_channel_score(b, now, false, peer_mask);
        return va > vb;
    });
    std::array<size_t, 4> anchors{ord.at(0), ord.at(1), ord.at(2), 9};

    for (size_t s = 0; g.run; ++s) {
        size_t idx = anchors.at(s % 4);
        tune(idx);
        uint64_t base = g.ok.load(std::memory_order_relaxed);
        int dwell = (g.id == 1) ? 180 : 760;
        for (int64_t end = now_ms() + dwell; now_ms() < end && g.run; sleep_abort(6)) {
            tx_ctrl(SYNC, kPlan.at(idx).n);
            if (g.ok.load(std::memory_order_relaxed) > base) {
                g.seen = g.switched = now_ms();
                g.busy = false;
                return;
            }
        }
    }
    g.busy = false;
}

void penalize_adjacent(size_t cur, int64_t now, int32_t penalty) noexcept {
    bool is5g = kPlan.at(cur).is5g;
    if (cur > 0 && kPlan.at(cur - 1).is5g == is5g) {
        int32_t s = g.stats.at(cur - 1).score.load(std::memory_order_relaxed);
        g.stats.at(cur - 1).score.store(std::max<int32_t>(0, s - penalty), std::memory_order_relaxed);
        int64_t b = g.stats.at(cur - 1).ban_until.load(std::memory_order_relaxed);
        g.stats.at(cur - 1).ban_until.store(std::max(b, now + 5000), std::memory_order_relaxed);
    }
    if (cur + 1 < kPlan.size() && kPlan.at(cur + 1).is5g == is5g) {
        int32_t s = g.stats.at(cur + 1).score.load(std::memory_order_relaxed);
        g.stats.at(cur + 1).score.store(std::max<int32_t>(0, s - penalty), std::memory_order_relaxed);
        int64_t b = g.stats.at(cur + 1).ban_until.load(std::memory_order_relaxed);
        g.stats.at(cur + 1).ban_until.store(std::max(b, now + 5000), std::memory_order_relaxed);
    }
}

void ctrl_thread() {
    set_rt(40);
    uint64_t pok = 0, pbad = 0, pgap = 0;
    int tick = 0;

    while (g.run.load(std::memory_order_relaxed)) {
        size_t cur = g.idx.load(std::memory_order_relaxed);
        if (++tick % 20 == 1) {
            int32_t sc = g.stats.at(cur).score.load(std::memory_order_relaxed) / 10;
            std::fprintf(stderr, "[LINK] ch=%u(%s) sc=%d ok=%lu bad=%lu gap=%lu ssr=%d rssi=%u snr=%u mcs=%u mask=0x%03x\n",
                kPlan.at(cur).n, kPlan.at(cur).is5g ? "5G" : "2.4G", sc, g.ok.load(), g.bad.load(),
                g.gaps.load(), g.ssr_vid.load(), g.l_rssi.load(), g.l_snr.load(), g.mcs.load(),
                g.p_bad_mask.load());
        }

        if (!sleep_abort(25)) break;
        if (uint8_t r = g.req_ch.exchange(0); r && r != kPlan.at(cur).n) {
            migrate(ch_idx(r), false, false);
            continue;
        }

        tx_ctrl(HB);
        int64_t now = now_ms(), silence = now - g.seen.load(std::memory_order_relaxed);
        if (silence > 1000) {
            recover();
            continue;
        }

        uint64_t ok_now = g.ok.load(std::memory_order_relaxed);
        uint64_t bad_now = g.bad.load(std::memory_order_relaxed);
        uint64_t gap_now = g.gaps.load(std::memory_order_relaxed);
        uint64_t dok = ok_now - pok, dbad = bad_now - pbad, dgap = gap_now - pgap;
        pok = ok_now; pbad = bad_now; pgap = gap_now;

        g.l_loss.store((dok + dgap) ? static_cast<uint8_t>((dgap * 100) / (dok + dgap)) : 0, std::memory_order_relaxed);

        uint8_t min_m = kPlan.at(cur).is5g ? 1 : 0;
        uint8_t m = g.mcs.load(std::memory_order_relaxed);
        uint8_t pr = g.p_rssi.load(std::memory_order_relaxed);
        uint8_t ps = g.p_snr.load(std::memory_order_relaxed);
        uint8_t pl = g.p_loss.load(std::memory_order_relaxed);

        uint8_t next_m = (pl > 12 || pr < 25 || ps < 10) ? min_m :
                         (pl > 4 || pr < 35 || ps < 16) ? (m > min_m ? m - 1 : min_m) :
                         (pl == 0 && pr > 55 && ps > 22 && m < 4) ? m + 1 : m;
        g.mcs.store(next_m, std::memory_order_relaxed);
        g.ssr_vid.store(pl > 2 || pr < 40 || ps < 16 || next_m <= 1, std::memory_order_relaxed);

        bool jammed = (dok == 0 && (dbad > 15 || silence > 250)) || (dbad > 25 && g.l_snr.load(std::memory_order_relaxed) < 8);
        bool degraded = (dgap >= 4 && dgap * 4 > dok + dgap);

        int32_t max_sc = kPlan.at(cur).is5g ? 1000 : 850;
        int32_t cur_sc = g.stats.at(cur).score.load(std::memory_order_relaxed);

        if (jammed) {
            g.stats.at(cur).score.store(std::max<int32_t>(0, cur_sc - 700), std::memory_order_relaxed);
            uint8_t lvl = g.stats.at(cur).ban_level.load(std::memory_order_relaxed);
            int64_t ban_ms = 15000LL << std::min<uint8_t>(lvl, 2); // 15s -> 30s -> 60s
            g.stats.at(cur).ban_level.store(std::min<uint8_t>(3, lvl + 1), std::memory_order_relaxed);
            g.stats.at(cur).ban_until.store(now + ban_ms, std::memory_order_relaxed);
            penalize_adjacent(cur, now, 210); // Contagion 30% aux voisins
        } else if (degraded) {
            g.stats.at(cur).score.store(std::max<int32_t>(0, cur_sc - 120), std::memory_order_relaxed);
        } else if (dok > 0) {
            int32_t min_snr = std::min<int32_t>(g.l_snr.load(std::memory_order_relaxed), ps) * 10;
            int32_t avg = g.stats.at(cur).avg_snr.load(std::memory_order_relaxed);
            avg = (avg * 85 + min_snr * 15) / 100;
            g.stats.at(cur).avg_snr.store(avg, std::memory_order_relaxed);

            int32_t target_sc = std::min<int32_t>(max_sc, 500 + (avg * 18) / 10 - static_cast<int32_t>(dbad * 5));
            cur_sc += (target_sc - cur_sc) / 10;
            g.stats.at(cur).score.store(cur_sc, std::memory_order_relaxed);

            // Réduction progressive du niveau de récidive si le canal reste stable
            if (cur_sc > 800 && tick % 200 == 0) {
                uint8_t lvl = g.stats.at(cur).ban_level.load(std::memory_order_relaxed);
                if (lvl > 0) g.stats.at(cur).ban_level.store(lvl - 1, std::memory_order_relaxed);
            }
        }

        uint16_t mask = 0;
        for (size_t i = 0; i < kPlan.size(); ++i) {
            int64_t ban = g.stats.at(i).ban_until.load(std::memory_order_relaxed);
            int32_t s = g.stats.at(i).score.load(std::memory_order_relaxed);
            if (i != cur && now > ban) {
                int32_t cap = kPlan.at(i).is5g ? 950 : 800;
                if (s < cap) {
                    s = std::min<int32_t>(cap, s + 1);
                    g.stats.at(i).score.store(s, std::memory_order_relaxed);
                }
            }
            if (now < ban || s < 450) mask |= (1u << i);
        }
        g.l_bad_mask.store(mask, std::memory_order_relaxed);

        if (now - g.switched.load(std::memory_order_relaxed) > 350 && (jammed || degraded)) {
            size_t candidate = best_channel(cur);
            if (candidate != cur) migrate(candidate, true, jammed);
        }
    }
}

int mk_udp(uint16_t p, int buf_sz) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &buf_sz, sizeof(buf_sz));
    setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &buf_sz, sizeof(buf_sz));
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    sockaddr_in b{AF_INET, htons(p), {htonl(INADDR_LOOPBACK)}, {}};
    if (bind(fd, reinterpret_cast<sockaddr*>(&b), sizeof(b)) < 0) { close(fd); return -1; }
    return fd;
}

int main(int argc, char** argv) {
    auto stop = [](int) { g.run = false; g.cv.notify_all(); };
    std::signal(SIGINT, stop);
    std::signal(SIGTERM, stop);

    g.id = (argc > 1 && std::string(*(argv + 1)) == "master") ? 1 : 2;
    if ((g.vid_fd = mk_udp(argc > 2 ? std::stoi(*(argv + 2)) : 5600, 65536)) < 0) return 1;
    if ((g.tel_fd = mk_udp(argc > 3 ? std::stoi(*(argv + 3)) : 5602, 16384)) < 0) return 1;
    g.vid_sink = {AF_INET, htons(argc > 4 ? std::stoi(*(argv + 4)) : 5601), {htonl(INADDR_LOOPBACK)}, {}};
    g.tel_sink = {AF_INET, htons(argc > 5 ? std::stoi(*(argv + 5)) : 5603), {htonl(INADDR_LOOPBACK)}, {}};

    libusb_context* ctx = nullptr;
    libusb_init(&ctx);
    libusb_device** list = nullptr;
    ssize_t n = libusb_get_device_list(ctx, &list);
    libusb_device_handle* h = nullptr;

    for (ssize_t i = 0; i < n; ++i) {
        libusb_device_descriptor d{};
        if (!libusb_get_device_descriptor(*(list + i), &d) && d.idVendor == 0x0b05 && d.idProduct == 0x17d2 && !libusb_open(*(list + i), &h)) {
            libusb_set_auto_detach_kernel_driver(h, 1);
            if (!libusb_claim_interface(h, 0)) break;
            libusb_close(h);
            h = nullptr;
        }
    }
    libusb_free_device_list(list, 1);
    if (!h) return 1;

    auto log = std::make_shared<Logger>();
    log->set_level(Logger::Level::Warn);
    WiFiDriver drv(log);
    if (!(g.radio = drv.CreateRadio(h, ctx))) return 1;

    g.radio->InitWrite(SelectedChannel{149, 0, CHANNEL_WIDTH_20});
    set_rt(50);

    std::thread rx_thr([] { set_rt(50); g.radio->StartRxLoop(on_rx); });
    scan_noise();
    tune(best_channel());

    g.seen = now_ms() + 3000;
    g.switched = now_ms() - 10000;
    std::thread ctrl_thr(ctrl_thread);

    alignas(64) std::array<uint8_t, kHdrOffset + kMaxPayload> buf{};
    init_tx_buf(buf.data());
    std::array<pollfd, 2> pfds{{{g.tel_fd, POLLIN, 0}, {g.vid_fd, POLLIN, 0}}};

    while (g.run.load(std::memory_order_relaxed)) {
        if (poll(pfds.data(), 2, 100) <= 0) continue;

        if (pfds.at(0).revents & POLLIN) {
            for (ssize_t r; (r = recv(g.tel_fd, buf.data() + kHdrOffset, kMaxPayload, 0)) > 0;) {
                if (!g.busy.load(std::memory_order_relaxed)) tx_zc(buf.data(), TELEM, 0, static_cast<uint16_t>(r), 2);
            }
        }

	if (pfds.at(1).revents & POLLIN) {
          for (ssize_t r; (r = recv(g.vid_fd, buf.data() + kHdrOffset, kMaxPayload, 0)) > 0;) {
            if (!g.busy.load(std::memory_order_relaxed)) {
              tx_zc(buf.data(), VIDEO, 0, static_cast<uint16_t>(r), g.ssr_vid.load(std::memory_order_relaxed) ? 2 : 1);
            }
            if (recv(g.tel_fd, buf.data() + kHdrOffset, kMaxPayload, MSG_PEEK) > 0) break;
          }
        }
    }

    g.radio->StopRxLoop();
    rx_thr.join();
    ctrl_thr.join();
    g.radio.reset();
    close(g.vid_fd);
    close(g.tel_fd);
    libusb_release_interface(h, 0);
    libusb_close(h);
    libusb_exit(ctx);
    return 0;
}
