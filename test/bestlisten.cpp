/*
g++ -std=c++20 -O2 bestlisten.cpp -I../devourer/src ../devourer/build/libdevourer.a $(pkg-config --cflags --libs libusb-1.0) -lpthread -o bestlisten

./bestlisten > /tmp/null

*/
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <memory>
#include <pthread.h>
#include <thread>
#include <vector>
#include <libusb.h>
#include "IRadio.h"
#include "RxPacket.h"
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

bool extract_hb(std::span<uint8_t> data, HbPayload& out) {
    if (data.size() < 24 + sizeof(HbPayload)) return false;
    for (size_t i = 24; i + sizeof(HbPayload) <= data.size(); ++i) {
        if (std::memcmp(data.data() + i, "OIPC", 4) == 0) {
            std::memcpy(&out, data.data() + i, sizeof(HbPayload));
            return (out.best_ch >= 1 && out.best_ch <= 165);
        }
    }
    return false;
}

int main() {
    struct sigaction sa{};
    sa.sa_handler = on_sig;
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);

    libusb_context* ctx = nullptr;
    if (libusb_init(&ctx) != 0) return 1;
    auto* h = libusb_open_device_with_vid_pid(ctx, 0x0b05, 0x17d2);
    if (!h) { std::cerr << "Carte 0b05:17d2 introuvable.\n"; libusb_exit(ctx); return 1; }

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
        if (!radio) return 1;

        // Demarre directement en 5 GHz (canal 36) pour eviter une bascule de bande au 1er saut
        radio->InitWrite({36, 0, CHANNEL_WIDTH_20});

        std::atomic<uint8_t> locked_ch{0};
        std::atomic<uint32_t> last_seq{0};
        std::atomic<uint16_t> last_sc10{0};
        std::atomic<int> last_rssi{0};
        std::atomic<int64_t> last_rx_ms{0};
        std::atomic<uint64_t> rx_total{0};

        auto now_ms = []() {
            return std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now().time_since_epoch()).count();
        };

        std::thread rx_th([&]() {
            sigset_t set;
            sigemptyset(&set);
            sigaddset(&set, SIGINT);
            sigaddset(&set, SIGTERM);
            pthread_sigmask(SIG_BLOCK, &set, nullptr);

            radio->StartRxLoop([&](const Packet& pkt) {
                if (pkt.RxAtrib.pkt_rpt_type != RX_PACKET_TYPE::NORMAL_RX) return;
                rx_total.fetch_add(1, std::memory_order_relaxed);
                if (pkt.RxAtrib.crc_err) return;

                HbPayload hb{};
                if (extract_hb(pkt.Data, hb)) {
                    locked_ch.store(hb.best_ch, std::memory_order_relaxed);
                    last_seq.store(hb.seq, std::memory_order_relaxed);
                    last_sc10.store(hb.score_x10, std::memory_order_relaxed);
                    last_rssi.store(pkt.RxAtrib.rssi[0], std::memory_order_relaxed);
                    last_rx_ms.store(now_ms(), std::memory_order_relaxed);
                }
            });
        });

        const std::vector<uint8_t> chans = {
            36,40,44,48,52,56,60,64,100,104,108,112,116,120,124,128,132,136,140,144,149,153,157,161,165,
            1,2,3,4,5,6,7,8,9,10,11,12,13};

        uint8_t tuned_ch = 0;
        size_t scan_idx = 0;
        std::cerr << "Demarrage de bestlisten 4Hz (Ctrl+C pour quitter)...\n";

        while (g_running.load(std::memory_order_relaxed)) {
            uint8_t target = locked_ch.load(std::memory_order_relaxed);
            int64_t age = now_ms() - last_rx_ms.load(std::memory_order_relaxed);

            if (target != 0 && age > 2000) {
                std::cerr << "\n[PERTE] Signal perdu -> recherche...\n";
                locked_ch.store(0, std::memory_order_relaxed);
                target = 0;
            }

            if (target != 0) {
                if (tuned_ch != target) {
                    tuned_ch = target;
                    try { radio->SetMonitorChannel({tuned_ch, 0, CHANNEL_WIDTH_20}); } catch (...) {}
                    std::cerr << "\n[VERROUILLE] Canal " << int(tuned_ch) << " (20 MHz)\n";
                }
                std::cerr << "  -> RX HB #" << last_seq.load() << " | Ch:" << int(tuned_ch)
                          << " | RSSI:" << last_rssi.load() << " | Score TX:" << (last_sc10.load() / 10.0)
                          << " | Age:" << age << "ms\n";
                for (int i = 0; i < 10 && g_running.load(std::memory_order_relaxed); ++i)
                    std::this_thread::sleep_for(50ms);
            } else {
                uint8_t ch = chans[scan_idx++ % chans.size()];
                std::cerr << "\r[SCAN] Ch:" << std::setw(3) << int(ch)
                          << " (Trames RX:" << rx_total.load() << ")   " << std::flush;
                try { radio->FastRetune(ch, true); } catch (...) {}
                for (int i = 0; i < 32 && g_running.load(std::memory_order_relaxed); ++i) {
                    if (locked_ch.load(std::memory_order_relaxed) != 0) break;
                    std::this_thread::sleep_for(10ms);
                }
            }
        }

        std::cerr << "\nArret de bestlisten...\n";
        radio->StopRxLoop();
        libusb_interrupt_event_handler(ctx);
        if (rx_th.joinable()) rx_th.join();
        radio->Stop();
    }
    libusb_release_interface(h, iface);
    libusb_close(h);
    libusb_exit(ctx);
    return 0;
}

