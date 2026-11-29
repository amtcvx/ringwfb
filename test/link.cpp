/*
g++ -O3 -std=c++20 link.cpp ../devourer/build/libdevourer.a -I../devourer/src -I../devourer/hal  $(pkg-config --cflags --libs libusb-1.0) -lpthread -o link

./link master 5600 5601
./link slave  5600 5601

*/
// g++ -O3 -std=c++20 link.cpp ../devourer/build/libdevourer.a -I../devourer/src -I../devourer/hal $(pkg-config --cflags --libs libusb-1.0) -lpthread -o link
// g++ -O3 -std=c++20 link.cpp ../devourer/build/libdevourer.a -I../devourer/src -I../devourer/hal $(pkg-config --cflags --libs libusb-1.0) -lpthread -o link
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <arpa/inet.h>
#include <libusb-1.0/libusb.h>
#include <sys/socket.h>
#include <unistd.h>
#include "RxPacket.h"
#include "WiFiDriver.h"

using namespace std::chrono;
struct Ch { uint8_t n; bool is5g; };
static constexpr std::array<Ch, 12> kPlan{{{149,1},{153,1},{157,1},{161,1},{165,1},{36,1},{40,1},{44,1},{48,1},{6,0},{1,0},{11,0}}};
enum Type : uint8_t { DATA = 1, HB = 2, REQ = 3, ACK = 4, SYNC = 5 };
constexpr uint32_t kMagic = 0x44564C4B;
constexpr uint16_t kMaxPayload = 1400;

#pragma pack(push, 1)
struct Rtap { uint8_t ver=0, pad=0; uint16_t len=12; uint32_t pres=(1u<<19); uint8_t known=0x07, flags=0, mcs=0, pad2=0; };
struct Dot11 { uint16_t fc=0x0008, dur=0; uint8_t a1[6]={0xFF,0xFF,0xFF,0xFF,0xFF,0xFF}, a2[6]={2,1,2,3,4,5}, a3[6]={2,9,8,7,6,5}; uint16_t seq=0; };
struct Pkt { uint32_t magic=kMagic; uint8_t id, type, target, fb_rssi, fb_loss; uint32_t seq; uint16_t len; uint8_t data[kMaxPayload]; };
#pragma pack(pop)

constexpr size_t kHdrSz = sizeof(Pkt) - sizeof(Pkt::data);
inline int64_t now_ms() { return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count(); }

struct Ctx {
    std::unique_ptr<IRadio> radio;
    uint8_t id = 1;
    int udp_fd = -1;
    sockaddr_in sink{};
    std::mutex mtx;
    std::atomic<size_t> idx{0};
    std::atomic<bool> run{true}, ack{false}, busy{false};
    std::atomic<uint8_t> req_ch{0}, mcs{2}, l_rssi{50}, l_loss{0}, p_rssi{50}, p_loss{0};
    std::atomic<uint32_t> tx_seq{0}, last_seq{0};
    std::atomic<uint64_t> ok{0}, bad{0}, gaps{0};
    std::atomic<int64_t> seen{0}, switched{0};
} g;

size_t ch_idx(uint8_t c) { for (size_t i = 0; i < kPlan.size(); ++i) if (kPlan[i].n == c) return i; return 0; }

void tune(size_t next) {
    bool cross;
    {
        std::lock_guard lk(g.mtx);
        cross = kPlan[g.idx].is5g != kPlan[next].is5g;
        g.idx = next;
        g.radio->FastRetune(kPlan[next].n, true);
    }
    std::this_thread::sleep_for(milliseconds(cross ? 500 : 40));
}

void tx(Type t, uint8_t tgt = 0, const void* d = nullptr, uint16_t l = 0) {
    alignas(64) thread_local std::array<uint8_t, sizeof(Rtap) + sizeof(Dot11) + sizeof(Pkt)> buf;
    Rtap r; Dot11 h;
    if (t == DATA) {
        r.mcs = g.mcs.load();
        if (r.mcs >= 2) r.flags |= 0x04; // Short Guard Interval (400ns)
    }
    uint16_t pl = std::min<uint16_t>(l, kMaxPayload);
    Pkt p{kMagic, g.id, t, tgt, g.l_rssi, g.l_loss, (t == DATA) ? ++g.tx_seq : 0u, pl, {}};
    std::memcpy(buf.data(), &r, sizeof(r));
    std::memcpy(buf.data() + sizeof(r), &h, sizeof(h));
    std::memcpy(buf.data() + sizeof(r) + sizeof(h), &p, kHdrSz);
    if (d && pl) std::memcpy(buf.data() + sizeof(r) + sizeof(h) + kHdrSz, d, pl);
    std::lock_guard lk(g.mtx);
    g.radio->send_packet(buf.data(), sizeof(r) + sizeof(h) + kHdrSz + pl);
}

void on_rx(const Packet& pkt) {
    if (pkt.RxAtrib.pkt_rpt_type != RX_PACKET_TYPE::NORMAL_RX) return;
    size_t len = pkt.Data.size() - (pkt.RxAtrib.fcs_present && pkt.Data.size() >= 4 ? 4 : 0);
    if (pkt.RxAtrib.crc_err || pkt.RxAtrib.icv_err) { g.bad++; return; }

    const uint8_t* raw = pkt.Data.data();
    for (size_t i = 0; i + kHdrSz <= len && i <= 64; ++i) {
        uint32_t m; std::memcpy(&m, raw + i, 4);
        if (m != kMagic) continue;
        Pkt hdr; std::memcpy(&hdr, raw + i, kHdrSz);
        if (hdr.id == g.id) return;

        g.ok++; g.seen = now_ms();
        if (pkt.RxAtrib.physt) g.l_rssi = std::max(pkt.RxAtrib.rssi[0], pkt.RxAtrib.rssi[1]);
        g.p_rssi = hdr.fb_rssi; g.p_loss = hdr.fb_loss;

        if (hdr.type == DATA) {
            if (hdr.seq) if (uint32_t prev = g.last_seq.exchange(hdr.seq); prev && hdr.seq > prev + 1) g.gaps += hdr.seq - prev - 1;
            if (hdr.len && i + kHdrSz + hdr.len <= len)
                sendto(g.udp_fd, raw + i + kHdrSz, hdr.len, MSG_DONTWAIT, reinterpret_cast<sockaddr*>(&g.sink), sizeof(g.sink));
        } else if (hdr.type == REQ) g.req_ch = hdr.target;
        else if (hdr.type == ACK) g.ack = true;
        return;
    }
    g.bad++;
}

void migrate(size_t next, bool init) {
    g.busy = true; g.mcs = 0;
    size_t old = g.idx; uint8_t tgt = kPlan[next].n;
    if (init) {
        g.ack = false;
        for (int i = 0; i < 8 && !g.ack && g.run; ++i) {
            if (g.id == 2 && g.req_ch) { g.busy = false; return; }
            tx(REQ, tgt); std::this_thread::sleep_for(milliseconds(4));
        }
        if (!g.ack) { g.busy = false; return; }
    } else {
        for (int i = 0; i < 8 && g.run; ++i) { tx(ACK, tgt); std::this_thread::sleep_for(milliseconds(3)); }
    }
    tune(next);
    uint64_t base = g.ok;
    for (int64_t end = now_ms() + (kPlan[old].is5g != kPlan[next].is5g ? 220 : 70); now_ms() < end && g.run; std::this_thread::sleep_for(milliseconds(5))) {
        tx(HB, tgt);
        if (g.ok > base) { g.seen = g.switched = now_ms(); g.busy = false; return; }
    }
    tune(old); g.busy = false;
}

void recover() {
    g.busy = true; g.mcs = 0; g.last_seq = 0;
    constexpr std::array<size_t, 4> anchors{0, 5, 9, 10};
    for (size_t s = 0; g.run; ++s) {
        size_t idx = anchors[s % 4];
        tune(idx);
        uint64_t base = g.ok;
        for (int64_t end = now_ms() + (g.id == 1 ? 800 : 3500); now_ms() < end && g.run; std::this_thread::sleep_for(milliseconds(20))) {
            tx(SYNC, kPlan[idx].n);
            if (g.ok > base) { g.seen = g.switched = now_ms(); g.busy = false; return; }
        }
    }
}

void ctrl_thread() {
    uint64_t pok = 0, pbad = 0, pgap = 0; int tick = 0;
    while (g.run) {
        if (++tick % 10 == 1) std::fprintf(stderr, "[LINK] ch=%u ok=%lu bad=%lu gap=%lu rssi=%u mcs=%u\n", kPlan[g.idx].n, g.ok.load(), g.bad.load(), g.gaps.load(), g.l_rssi.load(), g.mcs.load());
        std::this_thread::sleep_for(milliseconds(100));
        if (!g.run) break;
        if (uint8_t r = g.req_ch.exchange(0); r && r != kPlan[g.idx].n) { migrate(ch_idx(r), false); continue; }
        tx(HB);
        int64_t now = now_ms();
        if (now - g.seen > 2500) { recover(); continue; }

        uint64_t dok = g.ok - pok, dbad = g.bad - pbad, dgap = g.gaps - pgap;
        pok = g.ok; pbad = g.bad; pgap = g.gaps;
        g.l_loss = (dok + dgap) ? static_cast<uint8_t>((dgap * 100) / (dok + dgap)) : 0;

        uint8_t m = g.mcs, pr = g.p_rssi, pl = g.p_loss;
        g.mcs = (pl > 10 || pr < 25) ? 0 : (pl > 3 || pr < 35) ? (m ? m - 1 : 0) : (pl == 0 && pr > 55 && m < 3) ? m + 1 : m;

        bool bad_link = (dgap >= 3 && (dgap * 4 > dok + dgap)) || (dbad > 50 && g.l_rssi < 25);
        if (now - g.switched > 1500 && bad_link)
            migrate((g.idx + 1) % kPlan.size(), true);
    }
}

int main(int argc, char** argv) {
    auto stop = [](int) { g.run = false; };
    std::signal(SIGINT, stop); std::signal(SIGTERM, stop);
    g.id = (argc > 1 && std::string(argv[1]) == "master") ? 1 : 2;
    uint16_t in_p = argc > 2 ? std::stoi(argv[2]) : 5600, out_p = argc > 3 ? std::stoi(argv[3]) : 5601;

    if ((g.udp_fd = socket(AF_INET, SOCK_DGRAM, 0)) < 0) return 1;
    timeval tv{0, 200000}; setsockopt(g.udp_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    sockaddr_in b{AF_INET, htons(in_p), {htonl(INADDR_LOOPBACK)}, {}};
    if (bind(g.udp_fd, reinterpret_cast<sockaddr*>(&b), sizeof(b)) < 0) return 1;
    g.sink = {AF_INET, htons(out_p), {htonl(INADDR_LOOPBACK)}, {}};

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
    tune(ch_idx(6)); tune(ch_idx(149));
    g.seen = now_ms() + 5000; g.switched = now_ms() - 10000;

    std::thread rx_thr([] { g.radio->StartRxLoop(on_rx); }), ctrl_thr(ctrl_thread);
    alignas(64) uint8_t buf[kMaxPayload];
    while (g.run) if (ssize_t r = recv(g.udp_fd, buf, sizeof(buf), 0); r > 0 && !g.busy) tx(DATA, 0, buf, r);

    g.radio->StopRxLoop(); rx_thr.join(); ctrl_thr.join(); g.radio.reset();
    close(g.udp_fd); libusb_release_interface(h, 0); libusb_close(h); libusb_exit(ctx);
}
