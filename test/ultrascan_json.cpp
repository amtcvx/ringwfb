/*
g++ -std=c++20 -O2 ultrascan_json.cpp -I../devourer/src -L../devourer/build -ldevourer -lusb-1.0 -lpthread -o ultrascan_json
*/
#include <iostream>
#include <iomanip>
#include <vector>
#include <memory>
#include <algorithm>
#include <chrono>
#include <thread>
#include <atomic>
#include <csignal>
#include <cmath>
#include <unordered_map>
#include <libusb-1.0/libusb.h>

#include "WiFiDriver.h"
#include "DeviceConfig.h"
#include "IRadio.h"
#include "IRtlRadio.h"

using namespace std::chrono_literals;

struct ScanResult {
    int channel;
    float score;
    float total_cost;
    uint32_t cca_ofdm;
    uint32_t cca_cck;
    uint32_t fa_ofdm;
    uint32_t fa_cck;
};

// Gestionnaire RAII pour garantir la libération propre de libusb en toutes circonstances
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
    g_running.store(false);
}

// Convertit un numéro de canal Wi-Fi en fréquence centrale (MHz)
int channel_to_freq_mhz(int ch) {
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

    // Initialisation silencieuse du logger (coupe stderr et les événements JSON stdout)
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
            .Channel = 1,
            .ChannelOffset = 0,
            .ChannelWidth = CHANNEL_WIDTH_20
        });
    });

    // Attente initialisation matérielle initiale (~1.15s, interrompable par Ctrl+C)
    for (int i = 0; i < 23 && g_running.load(); ++i) {
        std::this_thread::sleep_for(50ms);
    }
    // Tous les canaux (38 canaux : 13 en 2.4 GHz + 25 en 5 GHz)
    const std::vector<int> ch_all_forward = {
        1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13,
        36, 40, 44, 48, 52, 56, 60, 64,
        100, 104, 108, 112, 116, 120, 124, 128, 132, 136, 140, 144,
        149, 153, 157, 161, 165
    };
    std::vector<int> ch_all_reverse = ch_all_forward;
    std::reverse(ch_all_reverse.begin(), ch_all_reverse.end());

    // Liste 5 GHz uniquement (25 canaux) pour les passes ultra-rapides sans changement de bande
    const std::vector<int> ch_5g_forward = {
        36, 40, 44, 48, 52, 56, 60, 64,
        100, 104, 108, 112, 116, 120, 124, 128, 132, 136, 140, 144,
        149, 153, 157, 161, 165
    };
    std::vector<int> ch_5g_reverse = ch_5g_forward;
    std::reverse(ch_5g_reverse.begin(), ch_5g_reverse.end());

    int current_band = 2; // Initialisé sur le canal 1 (2.4 GHz)
    uint64_t sweep_count = 0;

    // État persistant des 38 canaux et historique glissant (EMA)
    std::unordered_map<int, ScanResult> latest_state;
    std::unordered_map<int, float> ema_scores;
    for (int ch : ch_all_forward) {
        latest_state[ch] = ScanResult{ch, 0.0f, 0.0f, 0, 0, 0, 0};
        ema_scores[ch] = 0.0f;
    }

    if (g_running.load()) {
        std::cerr << "Demarrage du scan haute vitesse 20 MHz JSON (Ctrl+C pour arreter)...\n";
    }

    while (g_running.load()) {
        // Cycle sur 8 phases :
        // Phase 0 : FULL aller (2.4 -> 5 GHz, finit sur 5 GHz)
        // Phases 1..6 : 6 passes 5G aller/retour sans SetMonitorChannel (~160 ms chacune)
        // Phase 7 : FULL retour (5 -> 2.4 GHz, finit sur 2.4 GHz)
        const std::vector<int>* active_list = nullptr;
        const char* mode_tag = "FULL";

        uint64_t phase = sweep_count % 8;
        if (phase == 0) {
            active_list = &ch_all_forward;
            mode_tag = "FULL";
        } else if (phase == 7) {
            active_list = &ch_all_reverse;
            mode_tag = "FULL";
        } else if (phase % 2 == 1) {
            active_list = &ch_5g_reverse;
            mode_tag = "5G";
        } else {
            active_list = &ch_5g_forward;
            mode_tag = "5G";
        }

        auto t_start = std::chrono::steady_clock::now();

        for (int ch : *active_list) {
            if (!g_running.load()) break;

            int target_band = (ch <= 14) ? 2 : 5;

            if (target_band != current_band) {
                dev->SetMonitorChannel(SelectedChannel{
                    .Channel = static_cast<uint8_t>(ch),
                    .ChannelOffset = 0,
                    .ChannelWidth = CHANNEL_WIDTH_20
                });
                current_band = target_band;
                std::this_thread::sleep_for(1500us); // Stabilisation après changement de bande
            } else {
                rtl->FastRetune(ch, true);
                std::this_thread::sleep_for(600us);  // Stabilisation PLL rapide intra-bande
            }

            std::this_thread::sleep_for(4000us); // 4 ms fenêtre d'écoute
            auto e = rtl->GetRxEnergy(false);

            float score = ((e.cca_ofdm + e.cca_cck) * 2.0f) + ((e.fa_ofdm + e.fa_cck) * 1.0f);
            latest_state[ch] = ScanResult{ch, score, 0.0f, e.cca_ofdm, e.cca_cck, e.fa_ofdm, e.fa_cck};

            if (sweep_count == 0) {
                ema_scores[ch] = score;
            } else {
                ema_scores[ch] = 0.7f * ema_scores[ch] + 0.3f * score;
            }
        }

        if (!g_running.load()) break;

        auto t_end = std::chrono::steady_clock::now();
        auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(t_end - t_start).count();
        sweep_count++;

        // Pénalité de proximité spectrale (débordement des canaux voisins)
        auto get_neighbor_penalty = [&](int target_ch) -> float {
            int f_target = channel_to_freq_mhz(target_ch);
            float penalty = 0.0f;

            for (int other_ch : ch_all_forward) {
                if (other_ch == target_ch) continue;
                int df = std::abs(f_target - channel_to_freq_mhz(other_ch));

                float energy = std::max(latest_state[other_ch].score, ema_scores[other_ch]);
                if (energy <= 0.0f) continue;

                if (df <= 20) {
                    penalty += energy * 0.50f;
                } else if (df <= 40) {
                    penalty += energy * 0.15f;
                } else if (df <= 80) {
                    penalty += energy * 0.03f;
                }
            }
            return penalty;
        };

        // Pré-calcul du coût global sur les 38 canaux et construction du vecteur de tri
        std::vector<ScanResult> ranked_results;
        ranked_results.reserve(ch_all_forward.size());

        for (int ch : ch_all_forward) {
            auto& r = latest_state[ch];
            float self_energy = 0.6f * r.score + 0.4f * ema_scores[ch];
            r.total_cost = self_energy + get_neighbor_penalty(ch);
            ranked_results.push_back(r);
        }

        // Tri du Top 5 par coût global croissant
        std::sort(ranked_results.begin(), ranked_results.end(), [](const auto& a, const auto& b) {
            if (std::abs(a.total_cost - b.total_cost) > 0.01f) {
                return a.total_cost < b.total_cost;
            }
            return a.channel < b.channel;
        });

        // Sérialisation JSON sur stdout (1 ligne = 1 cycle complet)
        std::cout << std::fixed << std::setprecision(1)
                  << "{\"cycle\":" << sweep_count
                  << ",\"mode\":\"" << mode_tag << "\""
                  << ",\"elapsed_ms\":" << elapsed_ms
                  << ",\"best_ch\":" << ranked_results[0].channel
                  << ",\"top5\":[";

        for (size_t i = 0; i < std::min<size_t>(5, ranked_results.size()); ++i) {
            const auto& r = ranked_results[i];
            if (i > 0) std::cout << ",";
            std::cout << "{\"ch\":" << r.channel
                      << ",\"freq\":" << channel_to_freq_mhz(r.channel)
                      << ",\"cost\":" << r.total_cost
                      << ",\"score\":" << static_cast<int>(r.score)
                      << "}";
        }

        // Liste ordonnée des 38 canaux (du canal 1 au canal 165)
        std::cout << "],\"channels\":[";
        for (size_t i = 0; i < ch_all_forward.size(); ++i) {
            const auto& r = latest_state[ch_all_forward[i]];
            if (i > 0) std::cout << ",";
            std::cout << "{\"ch\":" << r.channel
                      << ",\"freq\":" << channel_to_freq_mhz(r.channel)
                      << ",\"cost\":" << r.total_cost
                      << ",\"score\":" << static_cast<int>(r.score)
                      << ",\"ema\":" << ema_scores[r.channel]
                      << ",\"cca_ofdm\":" << r.cca_ofdm
                      << ",\"cca_cck\":" << r.cca_cck
                      << ",\"fa_ofdm\":" << r.fa_ofdm
                      << ",\"fa_cck\":" << r.fa_cck
                      << "}";
        }
        std::cout << "]}\n" << std::flush;
    }

    std::cerr << "\nArret propre du scanner..." << std::endl;
    dev->Stop();

    if (usb.claimed) {
        libusb_release_interface(usb.handle, 0);
        usb.claimed = false;
    }

    std::atomic<bool> rx_done{false};
    std::thread killer([&]() {
        while (!rx_done.load()) {
            libusb_interrupt_event_handler(usb.ctx);
            std::this_thread::sleep_for(10ms);
        }
    });

    if (rx_thread.joinable()) {
        rx_thread.join();
    }
    rx_done.store(true);
    if (killer.joinable()) {
        killer.join();
    }

    dev.reset();
    return 0;
}

