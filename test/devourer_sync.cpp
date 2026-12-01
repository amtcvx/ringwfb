/*

g++ -std=c++20 -O2 devourer_sync.cpp -I../devourer/src -L../devourer/build -ldevourer -lusb-1.0 -lpthread -o devourer_sync

Station au sol
sudo ./devourer_sync --master
sudo ip addr add 10.0.0.1/24 dev tun0 && sudo ip link set tun0 mtu 1400 up

Drone / Caméra)
sudo ./devourer_sync --slave
sudo ip addr add 10.0.0.2/24 dev tun0 && sudo ip link set tun0 mtu 1400 up

ping 10.0.0.2
ssh pprz@10.0.0.2

*/
// Compilation : g++ -std=c++20 -O2 devourer_sync.cpp -I/chemin/devourer/src -L/chemin/devourer/build -ldevourer -lusb-1.0 -lpthread -o devourer_sync
// Lancement   : sudo ./devourer_sync --master   (puis: sudo ip addr add 10.0.0.1/24 dev tun0 && sudo ip link set tun0 mtu 1400 up)
//               sudo ./devourer_sync --slave    (puis: sudo ip addr add 10.0.0.2/24 dev tun0 && sudo ip link set tun0 mtu 1400 up)

#include <cstdint>
#include <cstring>
#include <cstdio>
#include <array>
#include <vector>
#include <algorithm>
#include <chrono>
#include <thread>
#include <atomic>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <linux/if.h>
#include <linux/if_tun.h>
#include <libusb-1.0/libusb.h>

#include "WiFiDriver.h"
#include "IRadio.h"
#include "RxPacket.h"
#include "DeviceConfig.h"
#include "UsbOpen.h"

constexpr uint16_t USB_VID_ASUS     = 0x0b05;
constexpr uint16_t USB_PID_USB_AC56 = 0x17d2;
constexpr uint8_t  PKT_TYPE_SYNC    = 0x01; // Trame de synchronisation canal
constexpr uint8_t  PKT_TYPE_IP      = 0x02; // Paquet IP (SSH) ou Heartbeat (32 octets)

// Signature MAC unique de votre liaison (BSSID local)
constexpr std::array<uint8_t, 6> LINK_BSSID = {0x02, 0xDE, 0xAD, 0xBE, 0xEF, 0x01};

struct __attribute__((packed)) SyncFrame {
    uint8_t  type;       // PKT_TYPE_SYNC (0x01)
    uint32_t magic;      // 0x44455653 ("DEVS")
    uint32_t seq;
    int8_t   rssi_dbm;
    int8_t   snr_db;
    uint8_t  next_ch;    // Meilleur canal cible IEEE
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
            if (e.ch == ch) {
                if (!ok || snr < 11) {
                    e.score = std::max(0.0f, e.score - 8.0f); // Pénalité progressive
                } else {
                    float q = std::clamp((snr - 6.0f) * 4.0f, 0.0f, 100.0f);
                    if (e.is_5g && rssi < -84) q -= 20.0f;
                    e.score = 0.7f * e.score + 0.3f * q;
                }
            } else {
                e.score = std::min(e.is_5g ? 80.0f : 65.0f, e.score + 0.2f);
            }
        }
    }
    uint8_t pickBest(uint8_t cur_ch, int8_t snr, uint8_t& out_mcs, uint32_t& guard_us) {
        Entry current = table_.front();
        Entry best    = table_.front();
        for (const auto& e : table_) {
            if (e.ch == cur_ch) current = e;
            if (e.score > best.score) best = e;
        }
        out_mcs = (snr >= 16) ? 3 : (snr >= 12) ? 2 : (snr >= 9) ? 1 : 0;

        // Hystérésis de +15 points : évite les oscillations entre deux canaux proches
        if (best.ch != cur_ch && best.score < (current.score + 15.0f)) {
            guard_us = 3000;
            return cur_ch;
        }
        guard_us = ((cur_ch <= 14) != !best.is_5g) ? 4500 : 3000;
        return best.ch;
    }
};

static uint32_t channelToMhz(uint8_t ch) {
    if (ch == 14) return 2484;
    if (ch >= 1 && ch <= 13) return 2407 + (static_cast<uint32_t>(ch) * 5);
    return 5000 + (static_cast<uint32_t>(ch) * 5);
}

static int openTun(const char* dev_name) {
    struct ifreq ifr{};
    int fd = open("/dev/net/tun", O_RDWR | O_NONBLOCK);
    if (fd < 0) return -1;
    ifr.ifr_flags = IFF_TUN | IFF_NO_PI;
    std::strncpy(ifr.ifr_name, dev_name, IFNAMSIZ - 1);
    if (ioctl(fd, TUNSETIFF, &ifr) < 0) { close(fd); return -1; }
    return fd;
}

static SelectedChannel makeChan20(uint8_t ch) {
    SelectedChannel sc{};
    sc.Channel = ch;
    sc.ChannelWidth = ChannelWidth_t::CHANNEL_WIDTH_20;
    sc.ChannelOffset = 0;
    return sc;
}

static void sendRadiotapFrame(IRadio* dev, bool is_master, uint8_t mcs, const void* payload, size_t len) {
    std::array<uint8_t, 1600> buf{};
    const std::array<uint8_t, 13> rtap = {
        0x00, 0x00, 0x0d, 0x00, 0x00, 0x00, 0x08, 0x00,
        0x07, 0x04, mcs, 0x00, 0x00
    };
    std::array<uint8_t, 24> hdr80211{};
    hdr80211.at(0) = 0x08;
    hdr80211.at(1) = 0x00;
    std::memcpy(hdr80211.data() + 4, LINK_BSSID.data(), 6);
    hdr80211.at(9) = is_master ? 0x02 : 0x01;
    std::memcpy(hdr80211.data() + 10, LINK_BSSID.data(), 6);
    hdr80211.at(15) = is_master ? 0x01 : 0x02;
    std::memcpy(hdr80211.data() + 16, LINK_BSSID.data(), 6);

    size_t total = rtap.size() + hdr80211.size() + len;
    if (total > buf.size()) return;
    std::memcpy(buf.data(), rtap.data(), rtap.size());
    std::memcpy(buf.data() + rtap.size(), hdr80211.data(), hdr80211.size());
    std::memcpy(buf.data() + rtap.size() + hdr80211.size(), payload, len);
    dev->send_packet(buf.data(), total);
}

static bool matchLinkMac(const std::span<uint8_t>& frame, bool i_am_master) {
    if (frame.size() < 25) return false;
    if (std::memcmp(frame.data() + 16, LINK_BSSID.data(), 6) != 0) return false;
    return (*(frame.data() + 9) == (i_am_master ? 0x01 : 0x02));
}

static uint64_t nowUs() {
    using namespace std::chrono;
    return duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
}
static int forwardTunToRadio(int tun_fd, IRadio* dev, bool is_master, uint8_t mcs) {
    std::array<uint8_t, 1500> ip_buf{};
    ip_buf.at(0) = PKT_TYPE_IP;
    int sent = 0;
    for (int i = 0; i < 8; ++i) {
        ssize_t n = read(tun_fd, ip_buf.data() + 1, ip_buf.size() - 1);
        if (n <= 0) break;
        sendRadiotapFrame(dev, is_master, mcs, ip_buf.data(), static_cast<size_t>(n) + 1);
        sent++;
    }
    return sent;
}

// ==================== RÔLE MAÎTRE (Station au sol) ====================
static void runMaster(IRadio* dev, int tun_fd) {
    BestChannelEngine engine;
    std::atomic<uint8_t>  cur_ch{149}, target_ch{149}, target_mcs{2};
    std::atomic<uint32_t> guard_us{3000}, rx_seq{0};
    std::atomic<int8_t>   last_rssi{-70}, last_snr{15};
    std::atomic<uint64_t> last_rx_us{nowUs()};
    std::atomic<bool>     linked{false};

    std::printf("[MASTER] Demarrage sur Ch %u (%u MHz - 20 MHz SGI 2x2)\n",
                cur_ch.load(), channelToMhz(cur_ch.load()));
    std::fflush(stdout);

    std::thread rx_thread([&]() {
        dev->StartRxLoop([&](const Packet& pkt) {
            if (pkt.RxAtrib.pkt_rpt_type != RX_PACKET_TYPE::NORMAL_RX) return;

            uint8_t ch = cur_ch.load();
            if (pkt.RxAtrib.crc_err) {
                int8_t jam_rssi = static_cast<int8_t>(std::max(*(pkt.RxAtrib.rssi + 0), *(pkt.RxAtrib.rssi + 1))) - 100;
                if (jam_rssi > -75) { // Pénalise uniquement si brouilleur proche et fort
                    engine.injectRssiSnr(ch, jam_rssi, 0, false);
                    uint32_t g_us = 3000;
                    uint8_t n_mcs = target_mcs.load();
                    target_ch.store(engine.pickBest(ch, 5, n_mcs, g_us));
                    guard_us.store(g_us);
                    target_mcs.store(n_mcs);
                }
                return;
            }

            if (!matchLinkMac(pkt.Data, true)) return;
            const uint8_t* p = pkt.Data.data() + 24;
            size_t plen = pkt.Data.size() - 24;

            if (*p == PKT_TYPE_IP) {
                if (plen > 32) write(tun_fd, p + 1, plen - 1);
                last_rx_us.store(nowUs());

                int8_t rssi = static_cast<int8_t>(std::max(*(pkt.RxAtrib.rssi + 0), *(pkt.RxAtrib.rssi + 1))) - 100;
                int8_t snr  = std::max(*(pkt.RxAtrib.snr + 0), *(pkt.RxAtrib.snr + 1));
                last_rssi.store(rssi);
                last_snr.store(snr);
                rx_seq.fetch_add(1);

                if (!linked.exchange(true)) {
                    std::printf("[MASTER] ACCROCHAGE ESCLAVE sur Ch %u (%u MHz) | RSSI=%d dBm SNR=%d dB\n",
                                ch, channelToMhz(ch), rssi, snr);
                    std::fflush(stdout);
                }

                engine.injectRssiSnr(ch, rssi, snr, true);
                uint32_t g_us = 3000;
                uint8_t n_mcs = target_mcs.load();
                uint8_t b_ch  = engine.pickBest(ch, snr, n_mcs, g_us);
                guard_us.store(g_us);
                target_mcs.store(n_mcs);
                target_ch.store(b_ch);
            }
        });
    });

    uint64_t last_sync_us = 0, last_hop_us = 0;
    while (true) {
        uint64_t now = nowUs();
        forwardTunToRadio(tun_fd, dev, true, target_mcs.load());

        // Perte de signal > 500 ms : recherche du prochain meilleur canal
        if ((now - last_rx_us.load()) > 500000) {
            last_rx_us.store(now);
            linked.store(false);
            uint8_t ch = cur_ch.load();
            engine.injectRssiSnr(ch, -95, 0, false);
            uint32_t g_us = 3000;
            uint8_t n_mcs = 0;
            uint8_t next = engine.pickBest(ch, 5, n_mcs, g_us);

            if (next != ch) {
                SyncFrame ctrl{PKT_TYPE_SYNC, 0x44455653, rx_seq.load(), -95, 0, next, n_mcs};
                sendRadiotapFrame(dev, true, 0, &ctrl, sizeof(ctrl));
                cur_ch.store(next);
                target_ch.store(next);
                last_hop_us = now;
                dev->FastRetune(next);
                std::printf("[MASTER] PERTE/RECHERCHE : Ch %u (%u MHz) -> Ch %u (%u MHz)\n",
                            ch, channelToMhz(ch), next, channelToMhz(next));
                std::fflush(stdout);
            }
        } else if ((now - last_sync_us) >= 20000) {
            last_sync_us = now;
            uint8_t ch = cur_ch.load(), next = target_ch.load(), mcs = target_mcs.load();

            // Interdit un nouveau saut volontaire avant 2 secondes (2 000 000 us)
            if (next != ch && (now - last_hop_us) < 2000000ULL) {
                next = ch;
                target_ch.store(ch);
            }

            SyncFrame ctrl{PKT_TYPE_SYNC, 0x44455653, rx_seq.load(), last_rssi.load(), last_snr.load(), next, mcs};
            sendRadiotapFrame(dev, true, 0, &ctrl, sizeof(ctrl));

            if (next != ch) {
                last_hop_us = now;
                std::this_thread::sleep_for(std::chrono::microseconds(guard_us.load()));
                cur_ch.store(next);
                dev->FastRetune(next);
                std::printf("[MASTER] SAUT SYNCHRO : Ch %u (%u MHz) -> Ch %u (%u MHz) | MCS=%u | RSSI=%d dBm SNR=%d dB\n",
                            ch, channelToMhz(ch), next, channelToMhz(next), mcs, last_rssi.load(), last_snr.load());
                std::fflush(stdout);
            }
        }
        std::this_thread::sleep_for(std::chrono::microseconds(500));
    }
    rx_thread.join();
}

// ==================== RÔLE ESCLAVE (Drone / Caméra) ====================
static void runSlave(IRadio* dev, int tun_fd) {
    std::atomic<uint8_t>  cur_ch{149}, target_ch{149}, cur_mcs{2};
    std::atomic<uint64_t> last_ctrl_us{nowUs()};
    std::atomic<bool>     linked{false};
    const std::array<uint8_t, 12> scan_list = {149, 153, 157, 161, 165, 36, 40, 44, 48, 1, 6, 11};
    size_t scan_idx = 0;

    std::printf("[SLAVE] Demarrage sur Ch %u (%u MHz - 20 MHz SGI 2x2)\n",
                cur_ch.load(), channelToMhz(cur_ch.load()));
    std::fflush(stdout);

    std::thread rx_thread([&]() {
        dev->StartRxLoop([&](const Packet& pkt) {
            if (pkt.RxAtrib.pkt_rpt_type != RX_PACKET_TYPE::NORMAL_RX) return;
            if (!matchLinkMac(pkt.Data, false)) return;

            const uint8_t* p = pkt.Data.data() + 24;
            size_t plen = pkt.Data.size() - 24;

            if (*p == PKT_TYPE_IP && plen > 32) {
                write(tun_fd, p + 1, plen - 1);
            } else if (*p == PKT_TYPE_SYNC && plen >= sizeof(SyncFrame)) {
                const auto* ctrl = reinterpret_cast<const SyncFrame*>(p);
                if (ctrl->magic == 0x44455653) {
                    last_ctrl_us.store(nowUs());
                    cur_mcs.store(ctrl->next_mcs);
                    target_ch.store(ctrl->next_ch);
                    if (!linked.exchange(true)) {
                        uint8_t ch = cur_ch.load();
                        std::printf("[SLAVE] ACCROCHAGE MAITRE sur Ch %u (%u MHz) | MCS=%u\n",
                                    ch, channelToMhz(ch), ctrl->next_mcs);
                        std::fflush(stdout);
                    }
                }
            }
        });
    });

    uint64_t last_tx_us = nowUs();
    std::array<uint8_t, 32> hb{};
    hb.at(0) = PKT_TYPE_IP;

    while (true) {
        uint64_t now = nowUs();
        uint8_t ch = cur_ch.load(), next = target_ch.load();

        if (next != ch) {
            uint32_t g_us = ((ch <= 14) != (next <= 14)) ? 4500 : 3000;
            std::this_thread::sleep_for(std::chrono::microseconds(g_us));
            cur_ch.store(next);
            dev->FastRetune(next);
            std::printf("[SLAVE] SAUT SYNCHRO : Ch %u (%u MHz) -> Ch %u (%u MHz) | MCS=%u\n",
                        ch, channelToMhz(ch), next, channelToMhz(next), cur_mcs.load());
            std::fflush(stdout);
        } else if ((now - last_ctrl_us.load()) > 60000) {
            last_ctrl_us.store(now);
            linked.store(false);
            uint8_t scan_ch = scan_list.at(scan_idx++ % scan_list.size());
            cur_ch.store(scan_ch);
            target_ch.store(scan_ch);
            cur_mcs.store(0);
            dev->FastRetune(scan_ch);
            std::printf("[SLAVE] RECHERCHE MAITRE : Ch %u (%u MHz) -> Ch %u (%u MHz)\n",
                        ch, channelToMhz(ch), scan_ch, channelToMhz(scan_ch));
            std::fflush(stdout);
        }

        int sent = forwardTunToRadio(tun_fd, dev, false, cur_mcs.load());
        if (sent > 0) {
            last_tx_us = now;
        } else if ((now - last_tx_us) >= 10000) {
            last_tx_us = now;
            sendRadiotapFrame(dev, false, cur_mcs.load(), hb.data(), hb.size());
        }
        std::this_thread::sleep_for(std::chrono::microseconds(500));
    }
    rx_thread.join();
}

// ==================== POINT D'ENTRÉE ====================
int main(int argc, char** argv) {
    if (argc < 2) { std::printf("Usage: %s --master | --slave\n", *(argv + 0)); return 1; }
    bool is_master = (std::strcmp(*(argv + 1), "--master") == 0);

    int tun_fd = openTun("tun0");
    if (tun_fd < 0) { std::perror("Erreur ouverture /dev/net/tun (lancer en root)"); return 1; }

    libusb_context* ctx = nullptr;
    libusb_init(&ctx);
    libusb_device_handle* h = libusb_open_device_with_vid_pid(ctx, USB_VID_ASUS, USB_PID_USB_AC56);
    if (!h) { std::fprintf(stderr, "Erreur : 0b05:17d2 introuvable\n"); return 1; }

    auto logger = std::make_shared<Logger>();
    logger->set_level(Logger::Level::Warn);
    std::shared_ptr<devourer::UsbDeviceLock> usb_lock;
    devourer::claim_interface_then_reset(h, 0, logger, false, usb_lock, "");

    WiFiDriver driver(logger);
    auto radio = driver.CreateRadio(h, ctx, usb_lock, {});
    radio->InitWrite(makeChan20(149));

    if (is_master) runMaster(radio.get(), tun_fd);
    else runSlave(radio.get(), tun_fd);

    radio.reset();
    close(tun_fd);
    libusb_close(h);
    libusb_exit(ctx);
    return 0;
}
