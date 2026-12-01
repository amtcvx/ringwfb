// Compilation : g++ -std=c++20 -O2 devourer_sync.cpp -I/chemin/devourer/src -L/chemin/devourer/build -ldevourer -lusb-1.0 -lpthread -o devourer_sync
// Lancement   : sudo ./devourer_sync --master   (Station au sol)
//               sudo ./devourer_sync --slave    (Drone / Caméra)

#include <array>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <vector>
#include <algorithm>
#include <chrono>
#include <thread>
#include <atomic>
#include <libusb-1.0/libusb.h>

#include "WiFiDriver.h"
#include "IRadio.h"
#include "RxPacket.h"
#include "DeviceConfig.h"
#include "UsbOpen.h"
#include "logger.h"

constexpr uint16_t USB_VID_ASUS     = 0x0b05;
constexpr uint16_t USB_PID_USB_AC56 = 0x17d2;
constexpr uint8_t  RESCUE_CH        = 6;    // Repli 2.4 GHz Ch 6 (20 MHz)
constexpr uint32_t FAILSAFE_MS      = 150;

struct __attribute__((packed)) SyncFrame {
    uint32_t magic;      // 0x44455653 ("DEVS")
    uint32_t seq;
    int8_t   rssi_dbm;   // RSSI combiné (dBm)
    int8_t   snr_db;     // SNR combiné (dB)
    uint8_t  next_ch;    // Prochain meilleur canal IEEE
    uint8_t  next_mcs;   // MCS 0..3 (Mono-flux sur 2 antennes)
};

class BestChannelEngine {
    struct Entry { uint8_t ch; bool is_5g; float score; };
    std::vector<Entry> table_;
public:
    BestChannelEngine() {
        for (uint8_t c : {36, 40, 44, 48, 149, 153, 157, 161, 165}) table_.push_back({c, true, 80.0f});
        for (uint8_t c : {1, 6, 11}) table_.push_back({c, false, 65.0f});
    }
    void injectRssiSnr(uint8_t ch, int8_t rssi, int8_t snr, bool ok) {
        for (auto& e : table_) {
            if (e.ch != ch) continue;
            if (!ok || snr < 10) e.score = std::max(0.0f, e.score - 15.0f);
            else {
                float q = std::clamp((snr - 6.0f) * 4.0f, 0.0f, 100.0f);
                if (e.is_5g && rssi < -84) q -= 20.0f; // Favorise 2.4 GHz en limite de portée
                e.score = 0.7f * e.score + 0.3f * q;
            }
        }
    }
    uint8_t pickBest(uint8_t cur_ch, int8_t snr, uint8_t& out_mcs, uint32_t& guard_us) {
        Entry best = table_.front();
        for (const auto& e : table_) if (e.score > best.score) best = e;
        out_mcs = (snr >= 16) ? 3 : (snr >= 12) ? 2 : (snr >= 9) ? 1 : 0;
        guard_us = ((cur_ch <= 14) != !best.is_5g) ? 4500 : 3000;
        return best.ch;
    }
};

static SelectedChannel makeChan20(uint8_t ch) {
    SelectedChannel sc{};
    sc.Channel = ch;
    sc.ChannelWidth = ChannelWidth_t::CHANNEL_WIDTH_20;
    sc.ChannelOffset = 0;
    return sc;
}

// Envoi Radiotap + 802.11 (20 MHz, MCS 0..3 mono-flux sur 2 antennes, SGI 400 ns)
static void sendRadiotapFrame(IRadio* dev, uint8_t mcs, const void* payload, size_t len) {
    std::array<uint8_t, 1600> buf{};
    const std::array<uint8_t, 13> rtap = {
        0x00, 0x00, 0x0d, 0x00, // version=0, len=13
        0x00, 0x00, 0x08, 0x00, // present: IEEE80211_RADIOTAP_MCS
        0x07,                   // known: BW(0x01) | MCS(0x02) | GI(0x04)
        0x04,                   // flags: BW_20(0x00) | SGI(0x04)
        mcs, 0x00, 0x00         // MCS 0..3 (dupliqué sur Path A + B)
    };
    std::array<uint8_t, 24> hdr80211{};
    hdr80211.at(0) = 0x08; // Frame Control : Data
    hdr80211.at(1) = 0x01;

    size_t total = rtap.size() + hdr80211.size() + len;
    if (total > buf.size()) return;

    std::memcpy(buf.data(), rtap.data(), rtap.size());
    std::memcpy(buf.data() + rtap.size(), hdr80211.data(), hdr80211.size());
    std::memcpy(buf.data() + rtap.size() + hdr80211.size(), payload, len);
    dev->send_packet(buf.data(), total);
}

static uint64_t nowUs() {
    using namespace std::chrono;
    return duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
}
// ==================== RÔLE MAÎTRE (Station au sol) ====================
static void runMaster(IRadio* dev) {
    BestChannelEngine engine;
    std::atomic<uint8_t>  cur_ch{149}, target_ch{149}, target_mcs{2};
    std::atomic<uint32_t> guard_us{3000}, rx_seq{0};
    std::atomic<int8_t>   last_rssi{-70}, last_snr{15};
    std::atomic<uint64_t> last_rx_us{nowUs()};

    // Thread RX dédié (ne fait AUCUN appel USB de contrôle pour éviter tout deadlock)
    std::thread rx_thread([&]() {
        dev->StartRxLoop([&](const Packet& pkt) {
            if (pkt.RxAtrib.pkt_rpt_type != RX_PACKET_TYPE::NORMAL_RX) return;
            last_rx_us.store(nowUs());

            // Extraction RSSI/SNR Antenne A (index 0) et Antenne B (index 1)
            int8_t rssi_a = static_cast<int8_t>(pkt.RxAtrib.rssi[0]) - 100;
            int8_t rssi_b = static_cast<int8_t>(pkt.RxAtrib.rssi[1]) - 100;
            int8_t rssi   = std::max(rssi_a, rssi_b);
            int8_t snr    = std::max(pkt.RxAtrib.snr[0], pkt.RxAtrib.snr[1]);

            last_rssi.store(rssi);
            last_snr.store(snr);
            rx_seq.fetch_add(1);

            uint8_t ch = cur_ch.load();
            engine.injectRssiSnr(ch, rssi, snr, !pkt.RxAtrib.crc_err);

            uint32_t g_us = 3000;
            uint8_t n_mcs = target_mcs.load();
            uint8_t b_ch  = engine.pickBest(ch, snr, n_mcs, g_us);
            guard_us.store(g_us);
            target_mcs.store(n_mcs);
            target_ch.store(b_ch);
        });
    });

    // Thread principal de contrôle (TX ordre de saut + FastRetune PLL)
    uint32_t last_sent_seq = 0;
    while (true) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        uint64_t now = nowUs();

        if ((now - last_rx_us.load()) > (FAILSAFE_MS * 1000ULL)) {
            if (cur_ch.load() != RESCUE_CH) {
                cur_ch.store(RESCUE_CH);
                target_ch.store(RESCUE_CH);
                target_mcs.store(0);
                dev->SetMonitorChannel(makeChan20(RESCUE_CH));
            }
            continue;
        }

        uint32_t seq = rx_seq.load();
        if (seq != last_sent_seq) {
            last_sent_seq = seq;
            uint8_t ch   = cur_ch.load();
            uint8_t next = target_ch.load();
            uint8_t mcs  = target_mcs.load();

            SyncFrame ctrl{0x44455653, seq, last_rssi.load(), last_snr.load(), next, mcs};
            sendRadiotapFrame(dev, 0, &ctrl, sizeof(ctrl)); // MCS 0 robuste pour contrôle

            if (next != ch) {
                std::this_thread::sleep_for(std::chrono::microseconds(guard_us.load()));
                cur_ch.store(next);
                dev->FastRetune(next); // Bascule PLL rapide (20 MHz)
            }
        }
    }
    rx_thread.join();
}

// ==================== RÔLE ESCLAVE (Drone / Caméra) ====================
static void runSlave(IRadio* dev) {
    std::atomic<uint8_t>  cur_ch{149}, target_ch{149}, cur_mcs{2};
    std::atomic<uint64_t> last_ctrl_us{nowUs()};
    std::array<uint8_t, 1200> video_buf{}; // Remplacer par votre lecture socket UDP 5600
    video_buf.fill(0xAA);			

    // Thread d'écoute des ordres de saut du Maître
    std::thread rx_thread([&]() {
        dev->StartRxLoop([&](const Packet& pkt) {
            if (pkt.Data.size() < 24 + sizeof(SyncFrame)) return;
            const auto* ctrl = reinterpret_cast<const SyncFrame*>(pkt.Data.data() + 24);
            if (ctrl->magic == 0x44455653) {
                last_ctrl_us.store(nowUs());
                cur_mcs.store(ctrl->next_mcs);
                target_ch.store(ctrl->next_ch);
            }
        });
    });

    // Boucle principale TX vidéo + exécution du saut PLL
    while (true) {
        uint8_t ch   = cur_ch.load();
        uint8_t next = target_ch.load();

        if (next != ch) {
            uint32_t g_us = ((ch <= 14) != (next <= 14)) ? 4500 : 3000;
            std::this_thread::sleep_for(std::chrono::microseconds(g_us));
            cur_ch.store(next);
            dev->FastRetune(next);
        } else if ((nowUs() - last_ctrl_us.load()) > (FAILSAFE_MS * 1000ULL) && ch != RESCUE_CH) {
            cur_ch.store(RESCUE_CH);
            target_ch.store(RESCUE_CH);
            cur_mcs.store(0);
            dev->SetMonitorChannel(makeChan20(RESCUE_CH));
        }
        sendRadiotapFrame(dev, cur_mcs.load(), video_buf.data(), video_buf.size());
        std::this_thread::sleep_for(std::chrono::microseconds(800));
    }
    rx_thread.join();
}

// ==================== POINT D'ENTRÉE ====================
int main(int argc, char** argv) {
    if (argc < 2) {
        std::printf("Usage: %s --master | --slave\n", *(argv + 0));
        return 1;
    }
    bool is_master = (std::strcmp(*(argv + 1), "--master") == 0);

    libusb_context* ctx = nullptr;
    libusb_init(&ctx);
    libusb_device_handle* h = libusb_open_device_with_vid_pid(ctx, USB_VID_ASUS, USB_PID_USB_AC56);
    if (!h) {
        std::fprintf(stderr, "Erreur : ASUS USB-AC56 (0b05:17d2) introuvable\n");
        return 1;
    }

    auto logger = std::make_shared<Logger>();
    std::shared_ptr<devourer::UsbDeviceLock> usb_lock;
    devourer::claim_interface_then_reset(h, 0, logger, false, usb_lock, "");

    devourer::DeviceConfig cfg{};
    WiFiDriver driver(logger);
    auto radio = driver.CreateRadio(h, ctx, usb_lock, cfg);
    if (!radio) {
        std::fprintf(stderr, "Erreur : CreateRadio a echoue\n");
        return 1;
    }

    radio->InitWrite(makeChan20(149)); // Initialisation TX+RX sur Ch 149 (20 MHz)

    if (is_master) runMaster(radio.get());
    else           runSlave(radio.get());

    radio.reset();
    libusb_close(h);
    libusb_exit(ctx);
    return 0;
}
