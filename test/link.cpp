/*
g++ -O3 -std=c++20 link.cpp ../devourer/build/libdevourer.a -I../devourer/src -I../devourer/hal  $(pkg-config --cflags --libs libusb-1.0) -lpthread -o link

./link master 5600 5601
./link slave  5600 5601

*/
// g++ -O3 -std=c++20 main.cpp build/libdevourer.a -Iinclude $(pkg-config --cflags --libs libusb-1.0) -lpthread -o link
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>
#include <libusb-1.0/libusb.h>
#include "WiFiDriver.h"
#include "RxPacket.h"

using namespace std::chrono;

struct Ch { uint8_t n; bool is5g; };
static const std::vector<Ch> kPlan = {
    {149,1},{153,1},{157,1},{161,1},{165,1},{36,1},{40,1},{44,1},{48,1},
    {6,0},{1,0},{11,0}
};

enum Type : uint8_t { DATA = 1, HB = 2, REQ = 3, ACK = 4, SYNC = 5 };
constexpr uint32_t kMagic = 0x44564C4B;
constexpr uint16_t kMaxPayload = 1400;

#pragma pack(push, 1)
struct Rtap { uint8_t ver=0, pad=0; uint16_t len=12; uint32_t pres=(1u<<19); uint8_t known=7, flags=0, mcs=0, pad2=0; };
struct Dot11 { uint16_t fc=0x0008, dur=0; uint8_t a1[6]={0xFF,0xFF,0xFF,0xFF,0xFF,0xFF}, a2[6]={2,1,2,3,4,5}, a3[6]={2,9,8,7,6,5}; uint16_t seq=0; };
struct Pkt { uint32_t magic=kMagic; uint8_t id, type, ch, target, fb_rssi, fb_loss; uint32_t seq; uint16_t len; uint8_t data[kMaxPayload]; };
#pragma pack(pop)

struct Ctx {
    std::unique_ptr<IRadio> radio;
    uint8_t id = 1;
    int udp_fd = -1;
    sockaddr_in sink_addr{};
    std::mutex io_mtx;
    size_t idx = 0;
    std::atomic<bool> run{true}, ack{false}, busy{false};
    std::atomic<uint8_t> req_ch{0}, data_mcs{2}, local_rssi{50}, local_loss{0}, peer_rssi{50}, peer_loss{0};
    std::atomic<uint32_t> tx_seq{0}, last_seq{0};
    std::atomic<uint64_t> rx_ok{0}, rx_bad{0}, gaps{0};
    steady_clock::time_point seen = steady_clock::now() + seconds(5), switched = steady_clock::now() - seconds(10);
} g;

size_t ch_idx(uint8_t c) {
    for (size_t i = 0; i < kPlan.size(); ++i) if (kPlan[i].n == c) return i;
    return 0;
}

void tune(size_t next) {
    bool cross = false;
    uint8_t ch_num = kPlan[next].n;
    {
        std::lock_guard<std::mutex> lk(g.io_mtx);
        cross = kPlan[g.idx].is5g != kPlan[next].is5g;
        g.idx = next;
        g.radio->FastRetune(ch_num, true);
    }
    std::this_thread::sleep_for(milliseconds(cross ? 550 : 50));
}

void tx(Type t, uint8_t tgt = 0, const void* d = nullptr, uint16_t l = 0) {
    Rtap r; Dot11 h;
    r.mcs = (t == DATA) ? g.data_mcs.load() : 0;
    uint16_t pl = std::min<uint16_t>(l, kMaxPayload);
    constexpr size_t hdr_sz = sizeof(Pkt) - sizeof(Pkt::data);
    std::vector<uint8_t> buf(sizeof(r) + sizeof(h) + hdr_sz + pl);
    Pkt p{kMagic, g.id, t, kPlan[g.idx].n, tgt, g.local_rssi.load(), g.local_loss.load(), ++g.tx_seq, pl, {}};
    std::memcpy(buf.data(), &r, sizeof(r));
    std::memcpy(buf.data() + sizeof(r), &h, sizeof(h));
    std::memcpy(buf.data() + sizeof(r) + sizeof(h), &p, hdr_sz);
    if (d && pl) std::memcpy(buf.data() + sizeof(r) + sizeof(h) + hdr_sz, d, pl);
    std::lock_guard<std::mutex> lk(g.io_mtx);
    g.radio->send_packet(buf.data(), buf.size());
}

void on_rx(const Packet& pkt) {
    if (pkt.RxAtrib.pkt_rpt_type != RX_PACKET_TYPE::NORMAL_RX) return;
    size_t len = pkt.Data.size();
    if (pkt.RxAtrib.fcs_present && len >= 4) len -= 4;

    if (pkt.RxAtrib.crc_err || pkt.RxAtrib.icv_err) {
        if (g.rx_bad < 3)
            std::fprintf(stderr, "[BAD_CRC] crc=%u icv=%u len=%zu rssi0=%u rssi1=%u\n",
                         pkt.RxAtrib.crc_err, pkt.RxAtrib.icv_err, len,
                         pkt.RxAtrib.rssi[0], pkt.RxAtrib.rssi[1]);
        g.rx_bad++;
        return;
    }

    constexpr size_t hdr_sz = sizeof(Pkt) - sizeof(Pkt::data);
    for (size_t i = 0; i + hdr_sz <= len && i <= 64; ++i) {
        uint32_t m = 0;
        std::memcpy(&m, pkt.Data.data() + i, 4);
        if (m == kMagic) {
            const auto* p = reinterpret_cast<const Pkt*>(pkt.Data.data() + i);
            if (p->id == g.id) return;
            g.rx_ok++;
            if (pkt.RxAtrib.physt) g.local_rssi = std::max(pkt.RxAtrib.rssi[0], pkt.RxAtrib.rssi[1]);
            g.peer_rssi = p->fb_rssi;
            g.peer_loss = p->fb_loss;
            if (std::unique_lock<std::mutex> lk(g.io_mtx, std::try_to_lock); lk.owns_lock())
                g.seen = steady_clock::now();
            uint32_t prev = g.last_seq.exchange(p->seq);
            if (prev && p->seq > prev + 1) g.gaps += (p->seq - prev - 1);
            if (p->type == DATA && p->len > 0 && i + hdr_sz + p->len <= len)
                sendto(g.udp_fd, p->data, p->len, MSG_DONTWAIT,
                       reinterpret_cast<const sockaddr*>(&g.sink_addr), sizeof(g.sink_addr));
            else if (p->type == REQ) g.req_ch = p->target;
            else if (p->type == ACK) g.ack = true;
            return;
        }
    }

    if (g.rx_bad < 3) {
        std::fprintf(stderr, "[NO_MAGIC] len=%zu :", len);
        for (size_t j = 0; j < std::min<size_t>(len, 36); ++j)
            std::fprintf(stderr, " %02x", pkt.Data[j]);
        std::fprintf(stderr, "\n");
    }
    g.rx_bad++;
}

void migrate(size_t next, bool init) {
    g.busy = true; g.data_mcs = 0;
    size_t old = g.idx; uint8_t tgt = kPlan[next].n;
    bool cross = kPlan[old].is5g != kPlan[next].is5g;
    if (init) {
        g.ack = false;
        for (int i = 0; i < 8 && !g.ack; ++i) { tx(REQ, tgt); std::this_thread::sleep_for(milliseconds(4)); }
    } else {
        for (int i = 0; i < 8; ++i) { tx(ACK, tgt); std::this_thread::sleep_for(milliseconds(3)); }
    }
    tune(next);
    uint64_t base = g.rx_ok;
    auto end = steady_clock::now() + milliseconds(cross ? 200 : 60);
    while (steady_clock::now() < end) {
        tx(HB, tgt);
        if (g.rx_ok > base) { g.seen = g.switched = steady_clock::now(); g.busy = false; return; }
        std::this_thread::sleep_for(milliseconds(5));
    }
    tune(old); g.busy = false;
}

void recover() {
    g.busy = true; g.data_mcs = 0;
    const size_t anchors[4] = {0, 5, 9, 10};
    for (size_t s = 0; g.run; ++s) {
        size_t idx = anchors[s % 4];
        tune(idx);
        uint64_t base = g.rx_ok;
        auto end = steady_clock::now() + milliseconds(g.id == 1 ? 800 : 3500);
        while (steady_clock::now() < end && g.run) {
            tx(SYNC, kPlan[idx].n);
            if (g.rx_ok > base) { g.seen = g.switched = steady_clock::now(); g.busy = false; return; }
            std::this_thread::sleep_for(milliseconds(20));
        }
    }
}

void ctrl_thread() {
    uint64_t p_ok = 0, p_bad = 0, p_gap = 0; int tick = 0;
    while (g.run) {
        if (++tick % 10 == 1)
            std::fprintf(stderr, "[LINK] ch=%u ok=%lu bad=%lu gap=%lu rssi=%u mcs=%u\n",
                         kPlan[g.idx].n, g.rx_ok.load(), g.rx_bad.load(), g.gaps.load(), g.local_rssi.load(), g.data_mcs.load());
        std::this_thread::sleep_for(milliseconds(100));
        if (uint8_t r = g.req_ch.exchange(0); r && r != kPlan[g.idx].n) { migrate(ch_idx(r), false); continue; }
        tx(HB);
        if (duration_cast<milliseconds>(steady_clock::now() - g.seen).count() > 2500) { recover(); continue; }

        uint64_t dok = g.rx_ok - p_ok, dbad = g.rx_bad - p_bad, dgap = g.gaps - p_gap;
        p_ok = g.rx_ok; p_bad = g.rx_bad; p_gap = g.gaps;
        g.local_loss = (dok + dgap) ? static_cast<uint8_t>((dgap * 100) / (dok + dgap)) : 0;

        uint8_t mcs = g.data_mcs.load(), prssi = g.peer_rssi.load(), ploss = g.peer_loss.load();
        if (ploss > 10 || prssi < 25) mcs = 0;
        else if (ploss > 3 || prssi < 35) { if (mcs > 0) mcs--; }
        else if (ploss == 0 && prssi > 55 && mcs < 5) mcs++;
        g.data_mcs = mcs;

        if (duration_cast<milliseconds>(steady_clock::now() - g.switched).count() > 4000 &&
            ((dgap > 5 && dgap > dok) || (dbad > 80 && g.local_rssi < 25)))
            migrate((g.idx + 1) % kPlan.size(), true);
    }
}

int main(int argc, char** argv) {
    g.id = (argc > 1 && std::string(argv[1]) == "master") ? 1 : 2;
    uint16_t in_p = (argc > 2) ? static_cast<uint16_t>(std::stoi(argv[2])) : 5600;
    uint16_t out_p = (argc > 3) ? static_cast<uint16_t>(std::stoi(argv[3])) : 5601;

    g.udp_fd = socket(AF_INET, SOCK_DGRAM, 0);
    sockaddr_in b{}; b.sin_family = AF_INET; b.sin_addr.s_addr = htonl(INADDR_LOOPBACK); b.sin_port = htons(in_p);
    if (g.udp_fd < 0 || bind(g.udp_fd, reinterpret_cast<sockaddr*>(&b), sizeof(b)) < 0) return 1;
    g.sink_addr.sin_family = AF_INET; g.sink_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK); g.sink_addr.sin_port = htons(out_p);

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

    auto logger = std::make_shared<Logger>(); logger->set_level(Logger::Level::Warn);
    WiFiDriver drv(logger); g.radio = drv.CreateRadio(h, ctx);
    if (!g.radio) return 1;

    g.radio->InitWrite(SelectedChannel{149, 0, CHANNEL_WIDTH_20});
    tune(ch_idx(6)); tune(ch_idx(149));

    std::thread rx_thr([&]() { g.radio->StartRxLoop(on_rx); });
    std::thread ctrl_thr(ctrl_thread);

    uint8_t udp_buf[kMaxPayload];
    while (g.run) {
        ssize_t r = recv(g.udp_fd, udp_buf, sizeof(udp_buf), 0);
        if (r > 0 && !g.busy) tx(DATA, 0, udp_buf, static_cast<uint16_t>(r));
    }

    g.radio->StopRxLoop(); rx_thr.join(); ctrl_thr.join(); g.radio.reset();
    close(g.udp_fd); libusb_release_interface(h, 0); libusb_close(h); libusb_exit(ctx);
}

