/*
g++ -std=c++20 -O2 bestlink.cpp -I../devourer/src ../devourer/build/libdevourer.a $(pkg-config --cflags --libs libusb-1.0) -lpthread -o bestlink

./bestlink >/dev/null

*/
#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <iomanip>
#include <ios>
#include <iostream>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>
#include <libusb.h>
#include "IRadio.h"
#include "IRtlRadio.h"
#include "RxSense.h"
#include "SelectedChannel.h"
#include "UsbOpen.h"
#include "WiFiDriver.h"
#include "logger.h"

using namespace std::chrono_literals;
std::atomic<bool> g_running{true};
void on_sig(int) { g_running.store(false, std::memory_order_relaxed); }

#pragma pack(push, 1)
struct HbPayload {
    char magic[4];
    uint32_t seq;
    uint8_t best_ch, band;
    uint16_t score_x10;
};
#pragma pack(pop)

std::vector<uint8_t> make_hb(uint32_t seq, uint8_t ch, double score) {
    uint8_t rtap[8] = {0, 0, 8, 0, 0, 0, 0, 0};
    uint8_t dot11[24] = {0x08, 0x00, 0, 0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
                         0x02, 0x0b, 0x05, 0x17, 0xd2, 0x01,
                         0x02, 0x0b, 0x05, 0x17, 0xd2, 0xff, 0, 0};
    uint16_t sc = static_cast<uint16_t>((seq & 0x0FFF) << 4);
    dot11[22] = sc & 0xFF;
    dot11[23] = (sc >> 8) & 0xFF;
    HbPayload p{{'O','I','P','C'}, seq, ch, uint8_t(ch <= 14 ? 2 : 5),
                uint16_t(std::min(65535.0, score * 10.0))};
    std::vector<uint8_t> f(rtap, rtap + 8);
    f.insert(f.end(), dot11, dot11 + 24);
    auto* b = reinterpret_cast<const uint8_t*>(&p);
    f.insert(f.end(), b, b + sizeof(p));
    return f;
}

struct ChState {
    uint8_t ch = 0;
    bool init = false;
    double ema = 1e9;
};

int main() {
    struct sigaction sa{};
    sa.sa_handler = on_sig;
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);

    libusb_context* ctx = nullptr;
    if (libusb_init(&ctx) != 0) return 1;
    auto* h = libusb_open_device_with_vid_pid(ctx, 0x0b05, 0x17d2);
    if (!h) { libusb_exit(ctx); return 1; }

    auto log = std::make_shared<Logger>();
    log->set_level(Logger::Level::Warn);
    std::shared_ptr<devourer::UsbDeviceLock> lock;
    if (devourer::claim_interface_reset_reopen(ctx, h, log, true, lock) != 0) {
        if (h) libusb_close(h);
        libusb_exit(ctx);
        return 1;
    }
    const int iface = devourer::find_wifi_interface(h);
    {
        WiFiDriver drv(log);
        auto radio = drv.CreateRadio(h, ctx, lock);
        auto* rtl = radio ? dynamic_cast<IRtlRadio*>(radio.get()) : nullptr;
        if (!rtl) return 1;

        SelectedChannel ch0{1, 0, CHANNEL_WIDTH_20};
        radio->InitWrite(ch0);

        const std::vector<uint8_t> chans = {
            1,2,3,4,5,6,7,8,9,10,11,12,13, 36,40,44,48,52,56,60,64,
            100,104,108,112,116,120,124,128,132,136,140,144,149,153,157,161,165};
        std::vector<ChState> st(chans.size());
        for (size_t i = 0; i < chans.size(); ++i) st[i].ch = chans[i];

        std::mutex mu;
        std::atomic<uint8_t> act_ch{0};
        std::atomic<double> act_sc{1e9};
        std::atomic<uint64_t> hb_tx{0};

        std::thread hb([&]() {
            uint32_t seq = 0;
            for (auto t = std::chrono::steady_clock::now() + 250ms; g_running; t += 250ms) {
                std::this_thread::sleep_until(t);
                uint8_t c = act_ch.load();
                if (!g_running || c == 0) continue;
                std::lock_guard<std::mutex> lk(mu);
                try {
                    radio->FastRetune(c, true);
                    std::this_thread::sleep_for(1200us);
                    for (int b = 0; b < 3; ++b) {
                        auto pkt = make_hb(++seq, c, act_sc.load());
                        if (radio->send_packet(pkt.data(), pkt.size())) ++hb_tx;
                        if (b < 2) std::this_thread::sleep_for(8ms);
                    }
                } catch (const std::ios_base::failure&) {}
            }
        });

        uint64_t cyc = 0;
        while (g_running) {
            auto t0 = std::chrono::steady_clock::now();
            bool fwd = (cyc % 2 == 0);
            for (size_t s = 0; s < chans.size() && g_running; ++s) {
                size_t i = fwd ? s : (chans.size() - 1 - s);
                std::lock_guard<std::mutex> lk(mu);
                try {
                    radio->FastRetune(chans[i], true);
                    std::this_thread::sleep_for(1200us);
                    (void)rtl->GetRxEnergy(false);
                    std::this_thread::sleep_for(4000us);
                    RxEnergy e = rtl->GetRxEnergy(false);
                    double sc = (e.valid_fa ? (e.cca_ofdm + e.cca_cck)*2.0 + e.fa_ofdm + e.fa_cck : 0)
                              + (e.valid_igi ? e.igi * 0.5 : 0);
                    st[i].ema = st[i].init ? (0.35 * sc + 0.65 * st[i].ema) : sc;
                    st[i].init = true;
                } catch (const std::ios_base::failure&) {}
            }
            if (!g_running) break;

            auto rk = st;
            std::sort(rk.begin(), rk.end(), [](auto& a, auto& b) { return a.ema < b.ema; });
            uint8_t cur = act_ch.load();
            double cur_sc = 1e9;
            for (auto& x : st) if (x.ch == cur && x.init) cur_sc = x.ema;

            if (cur == 0 || (rk[0].ch != cur && rk[0].ema < cur_sc * 0.75)) {
                cur = rk[0].ch;
                cur_sc = rk[0].ema;
                act_ch.store(cur);
                std::lock_guard<std::mutex> lk(mu);
                try { radio->SetMonitorChannel({cur, 0, CHANNEL_WIDTH_20}); } catch (...) {}
            }
            act_sc.store(cur_sc);
            auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now() - t0).count();
            std::cerr << "[#" << ++cyc << " " << ms << "ms] Ch:" << int(cur)
                      << " HB:" << hb_tx << " Top:" << int(rk[0].ch) << "(" << rk[0].ema << ")\n";
            std::this_thread::sleep_for(150ms);
        }
        if (hb.joinable()) hb.join();
        radio->Stop();
    }
    libusb_release_interface(h, iface);
    libusb_close(h);
    libusb_exit(ctx);
    return 0;
}

