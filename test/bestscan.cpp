/*
 *
g++ -std=c++20 -O2 bestscan.cpp     -I../devourer/src     ../devourer/build/libdevourer.a     $(pkg-config --cflags --libs libusb-1.0)     -lpthread -o bestscan

*/
#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <iomanip>
#include <ios>
#include <iostream>
#include <memory>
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

namespace {
std::atomic<bool> g_running{true};

void handle_signal(int) {
    g_running.store(false, std::memory_order_relaxed);
}

void install_signal_handlers() {
    struct sigaction sa{};
    sa.sa_handler = handle_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0; // Interruption immediate sur Ctrl+C
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);
}
} // namespace

struct CyclicChannelState {
    uint8_t channel = 0;
    int band = 0;
    bool initialized = false;
    double ema_score = 1e9;
    uint32_t last_cca = 0;
    uint32_t last_fa = 0;
    uint8_t last_igi = 0;
};

int main() {
    install_signal_handlers();

    constexpr uint16_t kTargetVid = 0x0b05;
    constexpr uint16_t kTargetPid = 0x17d2;

    libusb_context* usb_ctx = nullptr;
    if (libusb_init(&usb_ctx) != 0) {
        std::cerr << "Erreur libusb_init\n";
        return 1;
    }

    libusb_device_handle* handle =
        libusb_open_device_with_vid_pid(usb_ctx, kTargetVid, kTargetPid);
    if (!handle) {
        std::cerr << "Carte 0b05:17d2 introuvable (verifiez lsusb / droits root).\n";
        libusb_exit(usb_ctx);
        return 1;
    }

    Logger_t logger = std::make_shared<Logger>();
    logger->set_level(Logger::Level::Warn);
    std::shared_ptr<devourer::UsbDeviceLock> usb_lock;

    int usb_rc = devourer::claim_interface_reset_reopen(
        usb_ctx, handle, logger, /*do_reset=*/true, usb_lock);
    if (usb_rc != 0) {
        std::cerr << "Erreur USB (" << libusb_strerror(usb_rc) << ")\n";
        if (handle) libusb_close(handle);
        libusb_exit(usb_ctx);
        return 1;
    }

    const int wifi_iface = devourer::find_wifi_interface(handle);

    {
        WiFiDriver driver(logger);

        auto radio = driver.CreateRadio(handle, usb_ctx, usb_lock);
        auto* rtl = radio ? dynamic_cast<IRtlRadio*>(radio.get()) : nullptr;
        if (!rtl) {
            std::cerr << "Erreur : impossible d'initialiser la radio Realtek.\n";
            return 1;
        }

        std::cerr << "Initialisation de la puce RTL8812AU..." << std::flush;
        SelectedChannel init_ch{};
        init_ch.Channel = 1;
        init_ch.ChannelOffset = 0;
        init_ch.ChannelWidth = CHANNEL_WIDTH_20;
        radio->InitWrite(init_ch);
        std::cerr << " OK.\n" << std::flush;

        // 38 canaux complets : 2.4 GHz (1..13) + 5 GHz (36..165) en 20 MHz
        const std::vector<uint8_t> channels = {
            1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13,
            36, 40, 44, 48, 52, 56, 60, 64,
            100, 104, 108, 112, 116, 120, 124, 128, 132, 136, 140, 144,
            149, 153, 157, 161, 165
        };

        std::vector<CyclicChannelState> state(channels.size());
        for (size_t i = 0; i < channels.size(); ++i) {
            state[i].channel = channels[i];
            state[i].band = (channels[i] <= 14) ? 2 : 5;
        }

        constexpr auto kSettle = 1200us;       // 1.2 ms stabilisation PLL
        constexpr auto kDwell  = 4000us;       // 4.0 ms d'ecoute par canal
        constexpr auto kCyclePause = 150ms;    // Pause entre deux cycles
        constexpr double kEmaAlpha = 0.35;
        constexpr double kSwitchMargin = 0.75;

        uint8_t active_channel = 0;
        uint64_t cycle_count = 0;

        std::cerr << "Demarrage de bestscan (Ctrl+C pour arreter)...\n\n" << std::flush;

        while (g_running.load(std::memory_order_relaxed)) {
            auto t_cycle_start = std::chrono::steady_clock::now();
            const bool forward = (cycle_count % 2 == 0);

            for (size_t step = 0; step < channels.size(); ++step) {
                if (!g_running.load(std::memory_order_relaxed)) break;

                size_t idx = forward ? step : (channels.size() - 1 - step);
                uint8_t ch = channels[idx];

                try {
                    radio->FastRetune(ch, /*cache_rf=*/true);
                    std::this_thread::sleep_for(kSettle);

                    (void)rtl->GetRxEnergy(/*with_nhm=*/false);
                    std::this_thread::sleep_for(kDwell);

                    RxEnergy e = rtl->GetRxEnergy(/*with_nhm=*/false);

                    uint32_t cca = e.valid_fa ? (e.cca_ofdm + e.cca_cck) : 0;
                    uint32_t fa  = e.valid_fa ? (e.fa_ofdm + e.fa_cck) : 0;
                    uint8_t  igi = e.valid_igi ? e.igi : 0;

                    double instant_score = (cca * 2.0) + (fa * 1.0) + (igi * 0.5);

                    state[idx].last_cca = cca;
                    state[idx].last_fa  = fa;
                    state[idx].last_igi = igi;

                    if (!state[idx].initialized) {
                        state[idx].ema_score = instant_score;
                        state[idx].initialized = true;
                    } else {
                        state[idx].ema_score =
                            (kEmaAlpha * instant_score) + ((1.0 - kEmaAlpha) * state[idx].ema_score);
                    }

                } catch (const std::ios_base::failure&) {
                    continue;
                }
            }

            if (!g_running.load(std::memory_order_relaxed)) break;

            std::vector<CyclicChannelState> ranked = state;
            std::sort(ranked.begin(), ranked.end(), [](const CyclicChannelState& a, const CyclicChannelState& b) {
                return a.ema_score < b.ema_score;
            });

            double active_score = 1e9;
            for (const auto& s : state) {
                if (s.channel == active_channel && s.initialized) {
                    active_score = s.ema_score;
                    break;
                }
            }

            const auto& best = ranked[0];
            bool switched = false;

            if (active_channel == 0 || (best.channel != active_channel && best.ema_score < active_score * kSwitchMargin)) {
                active_channel = best.channel;
                switched = true;

                try {
                    SelectedChannel target{};
                    target.Channel = active_channel;
                    target.ChannelOffset = 0;
                    target.ChannelWidth = CHANNEL_WIDTH_20;
                    radio->SetMonitorChannel(target);
                } catch (const std::ios_base::failure&) {}
            }

            auto t_cycle_end = std::chrono::steady_clock::now();
            auto cycle_ms = std::chrono::duration_cast<std::chrono::milliseconds>(t_cycle_end - t_cycle_start).count();
            cycle_count++;

            std::cerr << "[Cycle #" << std::setw(4) << cycle_count << " | " << cycle_ms << " ms] "
                      << "Actif: Ch " << std::setw(3) << static_cast<int>(active_channel)
                      << (switched ? " [BASCULE]" : "        ")
                      << " | Top 3: ";

            for (size_t i = 0; i < std::min<size_t>(3, ranked.size()); ++i) {
                std::cerr << "Ch" << static_cast<int>(ranked[i].channel)
                          << "(" << std::fixed << std::setprecision(1) << ranked[i].ema_score << ") ";
            }
            std::cerr << "\n" << std::flush;

            std::this_thread::sleep_for(kCyclePause);
        }

        std::cerr << "\nArret propre de bestscan...\n" << std::flush;
        radio->Stop();
    }

    libusb_release_interface(handle, wifi_iface);
    libusb_close(handle);
    libusb_exit(usb_ctx);
    return 0;
}

