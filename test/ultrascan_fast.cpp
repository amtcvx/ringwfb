/*
g++ -std=c++20 -O3 -march=native -flto ultrascan_fast.cpp -I../devourer/src -L../devourer/build -ldevourer -lusb-1.0 -lpthread -o ultrascan_fast
*/
#include <iostream>
#include <array>
#include <vector>
#include <memory>
#include <algorithm>
#include <chrono>
#include <thread>
#include <atomic>
#include <csignal>
#include <cmath>
#include <libusb-1.0/libusb.h>

#include "WiFiDriver.h"
#include "DeviceConfig.h"
#include "IRadio.h"
#include "IRtlRadio.h"

using namespace std::chrono_literals;

constexpr size_t NUM_CHANNELS = 38;
constexpr size_t NUM_5G_CHANNELS = 25;

// Réglages haute vitesse (en microsecondes)
constexpr int64_t PLL_SETTLE_US = 300;   // Stabilisation PLL intra-bande
constexpr int64_t BAND_SETTLE_US = 1500; // Stabilisation changement de bande
constexpr int64_t DWELL_TIME_US = 2000;  // Fenêtre d'écoute pure (2 ms)

struct ScanResult {
    int channel;
    size_t idx;
    float score;
    float total_cost;
    uint32_t cca_ofdm;
    uint32_t cca_cck;
    uint32_t fa_ofdm;
    uint32_t fa_cck;
};

struct UsbSession {
    libusb_context* ctx = nullptr;
    libusb_device_handle* handle = nullptr;
    bool claimed = false;
    bool kernel_detached = false;

    ~UsbSession() {
        if (handle) {
            if (claimed) {
                libusb_release_interface(handle, 0);
            }
            if (kernel_detached) {
                libusb_attach_kernel_driver(handle, 0);
            }
            libusb_close(handle);
        }
        if (ctx) {
            libusb_exit(ctx);
        }
    }
};

static std::atomic<bool> g_running{true};

void handle_sigint(int) {
    g_running.store(false, std::memory_order_relaxed);
}

// Attente hybride haute précision (évite le jitter du scheduler Linux)
inline void precise_wait_us(int64_t us) {
    auto target = std::chrono::steady_clock::now() + std::chrono::microseconds(us);
    if (us > 250) {
        std::this_thread::sleep_for(std::chrono::microseconds(us - 150));
    }
    while (std::chrono::steady_clock::now() < target) {
        #if defined(__x86_64__) || defined(_M_X64)
            __builtin_ia32_pause();
        #elif defined(__aarch64__)
            asm volatile("yield" ::: "memory");
        #endif
    }
}

constexpr int channel_to_freq_mhz(int ch) {
    if (ch >= 1 && ch <= 13) return 2407 + ch * 5;
    if (ch == 14) return 2484;
    if (ch >= 36 && ch <= 177) return 5000 + ch * 5;
    return 0;
}

int main() {
    std::signal(SIGINT, handle_sigint);
    std::signal(SIGTERM, handle_sigint);

    UsbSession usb;
    if (libusb_init(&usb.ctx) < 0) {
        std::cerr << "Erreur d'initialisation libusb\n";
        return 1;
    }

    // ASUS USB-AC56 (RTL8812AU)
    usb.handle = libusb_open_device_with_vid_pid(usb.ctx, 0x0b05, 0x17d2);
    if (!usb.handle) {
        std::cerr << "Adaptateur 0b05:17d2 introuvable\n";
        return 1;
    }

    if (libusb_kernel_driver_active(usb.handle, 0) == 1) {
        if (libusb_detach_kernel_driver(usb.handle, 0) == 0) {
            usb.kernel_detached = true;
        }
    }

    if (libusb_claim_interface(usb.handle, 0) < 0) {
        std::cerr << "Impossible de reclamer l'interface USB 0\n";
        return 1;
    }
    usb.claimed = true;

    auto logger = std::make_shared<Logger>();
    logger->set_level(Logger::Level::Silent);
    logger->events().disable();

    WiFiDriver driver(logger);
    devourer::DeviceConfig cfg;

    auto dev = driver.CreateRadio(usb.handle, usb.ctx, nullptr, cfg);
    auto* rtl = dev ? dynamic_cast<IRtlRadio*>(dev.get()) : nullptr;
    if (!rtl) {
        std::cerr << "Echec de creation de la radio Realtek (IRtlRadio non supporte)\n";
        return 1;
    }

    std::thread rx_thread([&dev]() {
        auto dummyPacketCb = [](const Packet&) {};
        dev->Init(dummyPacketCb, SelectedChannel{
            .Channel = 36,
            .ChannelOffset = 0,
            .ChannelWidth = CHANNEL_WIDTH_20
        });
    });

    // Attente initialisation matérielle (~1.1s)
    for (int i = 0; i < 22 && g_running.load(); ++i) {
        std::this_thread::sleep_for(50ms);
    }

    // Table des 38 canaux (indices 0..12 = 2.4 GHz, indices 13..37 = 5 GHz)
    constexpr std::array<int, NUM_CHANNELS> channels = {
        1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13,
        36, 40, 44, 48, 52, 56, 60, 64,
        100, 104, 108, 112, 116, 120, 124, 128, 132, 136, 140, 144,
        149, 153, 157, 161, 165
    };

    // Pré-calcul de la matrice des poids de proximité spectrale (38x38)
    std::array<std::array<float, NUM_CHANNELS>, NUM_CHANNELS> penalty_matrix{};
    for (size_t i = 0; i < NUM_CHANNELS; ++i) {
        int fi = channel_to_freq_mhz(channels[i]);
        for (size_t j = 0; j < NUM_CHANNELS; ++j) {
            if (i == j) continue;
            int df = std::abs(fi - channel_to_freq_mhz(channels[j]));
            if (df <= 20) {
                penalty_matrix[i][j] = 0.50f;
            } else if (df <= 40) {
                penalty_matrix[i][j] = 0.15f;
            } else if (df <= 80) {
                penalty_matrix[i][j] = 0.03f;
            }
        }
    }

    // Séquences d'indices pré-générées
    std::array<size_t, NUM_CHANNELS> idx_all_fwd{};
    std::array<size_t, NUM_CHANNELS> idx_all_rev{};
    for (size_t i = 0; i < NUM_CHANNELS; ++i) {
        idx_all_fwd[i] = i;
        idx_all_rev[i] = NUM_CHANNELS - 1 - i;
    }

    std::array<size_t, NUM_5G_CHANNELS> idx_5g_fwd{};
    std::array<size_t, NUM_5G_CHANNELS> idx_5g_rev{};
    for (size_t i = 0; i < NUM_5G_CHANNELS; ++i) {
        idx_5g_fwd[i] = 13 + i;
        idx_5g_rev[i] = NUM_CHANNELS - 1 - i;
    }

    int current_band = 5; // Initialisé directement sur le canal 36 (5 GHz)
    uint64_t sweep_count = 0;

    std::array<ScanResult, NUM_CHANNELS> state{};
    std::array<float, NUM_CHANNELS> ema_scores{};
    std::array<float, NUM_CHANNELS> peak_energy{};

    for (size_t i = 0; i < NUM_CHANNELS; ++i) {
        state[i] = ScanResult{channels[i], i, 0.0f, 0.0f, 0, 0, 0, 0};
    }

    if (g_running.load()) {
        std::cout << "Demarrage du scan ultra-rapide 20 MHz (Ctrl+C pour arreter)...\n";
    }    while (g_running.load(std::memory_order_relaxed)) {
        // Cycle sur 20 phases :
        // Phase 0  : FULL aller (2.4 -> 5 GHz, finit sur 5 GHz)
        // Phase 1..18 : 18 passes 5G aller/retour pur
        // Phase 19 : FULL retour (5 -> 2.4 GHz, finit sur 2.4 GHz)
        const size_t* seq_ptr = nullptr;
        size_t seq_len = 0;
        const char* mode_tag = "5G  ";

        uint64_t phase = sweep_count % 20;
        if (phase == 0) {
            seq_ptr = idx_all_fwd.data();
            seq_len = NUM_CHANNELS;
            mode_tag = "FULL";
        } else if (phase == 19) {
            seq_ptr = idx_all_rev.data();
            seq_len = NUM_CHANNELS;
            mode_tag = "FULL";
        } else if (phase % 2 == 1) {
            seq_ptr = idx_5g_rev.data();
            seq_len = NUM_5G_CHANNELS;
        } else {
            seq_ptr = idx_5g_fwd.data();
            seq_len = NUM_5G_CHANNELS;
        }

        auto t_start = std::chrono::steady_clock::now();

        for (size_t k = 0; k < seq_len; ++k) {
            if (!g_running.load(std::memory_order_relaxed)) break;

            size_t idx = seq_ptr[k];
            int ch = channels[idx];
            int target_band = (idx < 13) ? 2 : 5;

            if (target_band != current_band) {
                dev->SetMonitorChannel(SelectedChannel{
                    .Channel = static_cast<uint8_t>(ch),
                    .ChannelOffset = 0,
                    .ChannelWidth = CHANNEL_WIDTH_20
                });
                current_band = target_band;
                precise_wait_us(BAND_SETTLE_US);
            } else {
                rtl->FastRetune(ch, true);
                precise_wait_us(PLL_SETTLE_US);
            }

            // Fenêtre d'écoute + lecture et remise à zéro en un seul transfert USB
            precise_wait_us(DWELL_TIME_US);
            auto e = rtl->GetRxEnergy(true);

            float score = ((e.cca_ofdm + e.cca_cck) * 2.0f) + ((e.fa_ofdm + e.fa_cck) * 1.0f);
            state[idx].score = score;
            state[idx].cca_ofdm = e.cca_ofdm;
            state[idx].cca_cck = e.cca_cck;
            state[idx].fa_ofdm = e.fa_ofdm;
            state[idx].fa_cck = e.fa_cck;

            if (sweep_count == 0) {
                ema_scores[idx] = score;
            } else {
                // Alpha plus réactif sur 2.4 GHz (scanné moins souvent)
                float alpha = (idx < 13) ? 0.50f : 0.30f;
                ema_scores[idx] = (1.0f - alpha) * ema_scores[idx] + alpha * score;
            }
        }

        if (!g_running.load(std::memory_order_relaxed)) break;

        auto t_end = std::chrono::steady_clock::now();
        auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(t_end - t_start).count();
        sweep_count++;

        // Pré-calcul du max(score, ema) par canal
        for (size_t i = 0; i < NUM_CHANNELS; ++i) {
            peak_energy[i] = std::max(state[i].score, ema_scores[i]);
        }

        // Calcul du coût global via la matrice pré-calculée
        std::array<ScanResult, NUM_CHANNELS> results = state;
        for (size_t i = 0; i < NUM_CHANNELS; ++i) {
            float self_energy = 0.6f * results[i].score + 0.4f * ema_scores[i];
            float penalty = 0.0f;
            const auto& weights = penalty_matrix[i];

            for (size_t j = 0; j < NUM_CHANNELS; ++j) {
                penalty += peak_energy[j] * weights[j];
            }
            results[i].total_cost = self_energy + penalty;
        }

        // Tri partiel sur les 5 premiers éléments uniquement
        std::partial_sort(results.begin(), results.begin() + 5, results.end(),
            [](const auto& a, const auto& b) {
                if (std::abs(a.total_cost - b.total_cost) > 0.01f) {
                    return a.total_cost < b.total_cost;
                }
                return a.channel < b.channel;
            });

        std::cout << "[Cycle #" << sweep_count << " (" << mode_tag << ") | " << elapsed_ms << " ms] Top 5 : ";
        for (size_t i = 0; i < 5; ++i) {
            std::cout << "CH" << results[i].channel
                      << "(c=" << static_cast<int>(std::round(results[i].total_cost))
                      << ",s=" << static_cast<int>(results[i].score) << ") ";
        }
        std::cout << "\n";
    }

    std::cout << "\nArret propre du scanner..." << std::endl;
    dev->Stop();

    // Débloque immédiatement les transferts USB bulk/interrupt en attente dans rx_thread
    if (usb.claimed) {
        libusb_release_interface(usb.handle, 0);
        usb.claimed = false;
    }

    std::atomic<bool> rx_done{false};
    std::thread killer([&]() {
        while (!rx_done.load(std::memory_order_relaxed)) {
            libusb_interrupt_event_handler(usb.ctx);
            std::this_thread::sleep_for(5ms);
        }
    });

    if (rx_thread.joinable()) {
        rx_thread.join();
    }
    rx_done.store(true, std::memory_order_relaxed);
    if (killer.joinable()) {
        killer.join();
    }

    dev.reset();
    return 0;
}

