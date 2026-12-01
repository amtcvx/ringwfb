/*

g++ -std=c++20 -O2 rf_tunnel.cpp -I../devourer/src -L../devourer/build -ldevourer -lusb-1.0 -lpthread -o rf_tunnel

sudo ./rf_tunnel --master

sudo ./rf_tunnel --slave

ssh pprz@10.0.0.2

*/
#include "WiFiDriver.h"
#include "RxPacket.h"
#include <libusb-1.0/libusb.h>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <linux/if.h>
#include <linux/if_tun.h>
#include <mutex>
#include <string>
#include <sys/ioctl.h>
#include <thread>
#include <unistd.h>
#include <vector>
#include <cstdio>
#include <unistd.h>

constexpr uint16_t USB_VID  = 0x0b05;
constexpr uint16_t USB_PID  = 0x17d2;
constexpr uint8_t  CHAN_5G  = 149;        // Canal nominal 5 GHz
constexpr uint8_t  CHAN_2G  = 6;          // Canal de secours / RDV 2.4 GHz
constexpr uint32_t HB_MAGIC = 0x48425431; // "HBT1"

// 25 canaux 5 GHz (UNII-1 à UNII-3) + 4 canaux 2.4 GHz
const std::vector<uint8_t> SCAN_LIST = {
    149, 153, 157, 161, 165, 36, 40, 44, 48, 52, 56, 60, 64,
    100, 104, 108, 112, 116, 120, 124, 128, 132, 136, 140, 144,
    1, 6, 11, 13
};

// 3 canaux de rendez-vous rapides pour ré-acquisition esclave (< 1.5 s)
constexpr std::array<uint8_t, 3> RDV_CHANS = {149, 36, 6};

enum PktType : uint8_t { PKT_HEARTBEAT = 0x01, PKT_IP_TUNNEL = 0x02 };

// 11 octets Radiotap (20MHz + SGI + STBC 2 antennes) + 24 octets 802.11 Data
constexpr std::array<uint8_t, 35> TX_HEADER = {
    0x00, 0x00, 0x0b, 0x00, 0x00, 0x00, 0x08, 0x00,
    0x27, 0x24, 0x00, // known=0x27, flags=SGI|STBC|20MHz, mcs=0 (index 10)
    0x08, 0x01, 0x00, 0x00,
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, // Dst MAC (Broadcast)
    0x12, 0x34, 0x56, 0x78, 0x9a, 0xbc, // Src MAC
    0x12, 0x34, 0x56, 0x78, 0x9a, 0xbc, // BSSID de filtrage
    0x00, 0x00
};

#pragma pack(push, 1)
struct HeartbeatMsg {
    uint32_t magic       = HB_MAGIC;
    uint32_t seq         = 0;
    uint8_t  active_chan = CHAN_5G;
    uint8_t  next_chan   = CHAN_5G;
    int8_t   peer_rssi   = -100;
    int8_t   peer_snr    = 0;
};
#pragma pack(pop)

static int setup_tun(const char* name, const char* cidr) {
    int fd = open("/dev/net/tun", O_RDWR);
    if (fd < 0) return -1;
    struct ifreq ifr{};
    ifr.ifr_flags = IFF_TUN | IFF_NO_PI;
    std::strncpy(ifr.ifr_name, name, IFNAMSIZ);
    if (ioctl(fd, TUNSETIFF, &ifr) < 0) { close(fd); return -1; }
    std::string cmd = "ip addr add " + std::string(cidr) + " dev " + name +
                      " && ip link set dev " + name + " mtu 1400 up";
    std::system(cmd.c_str());
    return fd;
}
class RadioEngine {
public:
    std::atomic<uint8_t> current_chan{CHAN_5G};
    std::atomic<int8_t>  last_rssi{-100};
    std::atomic<int8_t>  last_snr{0};
    std::atomic<int8_t>  remote_rssi{-100};
    std::atomic<int8_t>  remote_snr{0};
    std::atomic<int64_t> last_rx_ms{0};

    ~RadioEngine() {
        if (rx_thread_.joinable()) rx_thread_.detach();
    }

    bool init(int tun_fd) {
        tun_fd_ = tun_fd;
        setenv("DEVOURER_RX_NOISE_FLOOR", "1", 1); // Active la mesure matérielle NHM sans trame

        libusb_init(&ctx_);
        handle_ = libusb_open_device_with_vid_pid(ctx_, USB_VID, USB_PID);
        if (!handle_) return false;
        if (libusb_kernel_driver_active(handle_, 0) == 1)
            libusb_detach_kernel_driver(handle_, 0);
        libusb_claim_interface(handle_, 0);

        auto logger = std::make_shared<Logger>();
        logger->set_level(Logger::Level::Error);

        driver_ = std::make_unique<WiFiDriver>(logger);
        radio_  = driver_->CreateRadio(handle_);

        SelectedChannel cfg{CHAN_5G, 0, CHANNEL_WIDTH_20};
        radio_->InitWrite(cfg);

        rx_thread_ = std::thread([this]() {
            radio_->StartRxLoop([this](const Packet& pkt) { on_rx(pkt); });
        });

        last_rx_ms = now_ms();
        return true;
    }

    void send_frame(PktType type, const void* data, size_t len, uint8_t mcs) {
        std::vector<uint8_t> buf(TX_HEADER.begin(), TX_HEADER.end());
        buf.at(10) = (mcs > 7) ? 7 : mcs;
        buf.push_back(static_cast<uint8_t>(type));
        const auto* ptr = static_cast<const uint8_t*>(data);
        buf.insert(buf.end(), ptr, ptr + len);

        std::lock_guard<std::mutex> lk(tx_mtx_);
        radio_->send_packet(buf.data(), buf.size());
    }

    void switch_channel(uint8_t new_chan) {
        if (current_chan == new_chan) return;
        std::lock_guard<std::mutex> lk(tx_mtx_);
        radio_->FastRetune(new_chan);
        current_chan = new_chan;
        std::cout << "\n[RF] Bascule sur canal " << static_cast<int>(new_chan) << std::endl;
    }

    uint8_t micro_scan() {
        uint8_t saved_chan = current_chan.load();
        uint8_t prev_band  = (saved_chan > 14) ? 5 : 2;
        uint8_t best_chan  = saved_chan;
        int best_score     = -9999;

        for (uint8_t ch : SCAN_LIST) {
            if (ch == saved_chan) continue;
            uint8_t band = (ch > 14) ? 5 : 2;
            {
                std::lock_guard<std::mutex> lk(tx_mtx_);
                radio_->FastRetune(ch);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds((band != prev_band) ? 15 : 6));
            prev_band = band;

            auto qual = radio_->GetRxQuality();
            int noise = (qual.abs_noise_floor_dbm < 0)
                            ? static_cast<int>(qual.abs_noise_floor_dbm)
                            : static_cast<int>(qual.noise_floor_dbm);
            int score = -noise + ((band == 5) ? 10 : 0);
            if (score > best_score) { best_score = score; best_chan = ch; }
        }

        {
            std::lock_guard<std::mutex> lk(tx_mtx_);
            radio_->FastRetune(saved_chan);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
        return best_chan;
    }

    static int64_t now_ms() {
        using namespace std::chrono;
        return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
    }

private:
    void on_rx(const Packet& pkt) {
        if (pkt.RxAtrib.pkt_rpt_type != RX_PACKET_TYPE::NORMAL_RX || pkt.RxAtrib.crc_err) return;

        size_t fcs_len = pkt.RxAtrib.fcs_present ? 4 : 0;
        if (pkt.Data.size() <= 25 + fcs_len) return;

        // Vérification du BSSID (offset 16 dans la trame 802.11 = offset 27 dans TX_HEADER)
        if (std::memcmp(pkt.Data.data() + 16, TX_HEADER.data() + 27, 6) != 0) return;

        // Meilleur RSSI et SNR entre les deux antennes (chaîne A [0] et chaîne B)
        uint8_t raw_rssi = std::max(pkt.RxAtrib.rssi[0], pkt.RxAtrib.rssi[1]);
        last_rssi  = static_cast<int8_t>(static_cast<int>(raw_rssi) - 100);
        last_snr   = std::max(pkt.RxAtrib.snr[0], pkt.RxAtrib.snr[1]);
        last_rx_ms = now_ms();

        uint8_t type = pkt.Data[24];
        size_t payload_len = pkt.Data.size() - 25 - fcs_len;
        const uint8_t* payload = pkt.Data.data() + 25;

        if (type == PKT_HEARTBEAT && payload_len >= sizeof(HeartbeatMsg)) {
            const auto* hb = reinterpret_cast<const HeartbeatMsg*>(payload);
            if (hb->magic == HB_MAGIC) {
                remote_rssi = hb->peer_rssi;
                remote_snr  = hb->peer_snr;
                uint8_t desired = (hb->next_chan != hb->active_chan) ? hb->next_chan : hb->active_chan;
                if (desired != current_chan) switch_channel(desired);
            }
        } else if (type == PKT_IP_TUNNEL && payload_len > 0) {
            write(tun_fd_, payload, payload_len);
        }
    }

    int tun_fd_{-1};
    libusb_context* ctx_{nullptr};
    libusb_device_handle* handle_{nullptr};
    std::unique_ptr<WiFiDriver> driver_;
    std::shared_ptr<IRadio> radio_;
    std::mutex tx_mtx_;
    std::thread rx_thread_;
};
int main(int argc, char** argv) {
    bool is_master     = (argc > 1 && std::string(argv[1]) == "--master");
    const char* tun_ip = is_master ? "10.0.0.1/24" : "10.0.0.2/24";

    int tun_fd = setup_tun("tun0", tun_ip);
    if (tun_fd < 0) {
        std::cerr << "Erreur /dev/net/tun (lancer avec sudo)\n";
        return 1;
    }

    int console_fd = dup(STDOUT_FILENO);       // Sauvegarde le vrai terminal
    FILE* console_out = fdopen(console_fd, "w");
    std::freopen("/dev/null", "w", stdout);    // Absorbe tous les {"ev":"init.timing",...} de devourer

    RadioEngine engine;
    if (!engine.init(tun_fd)) {
        std::cerr << "Adaptateur 0b05:17d2 introuvable\n";
        return 1;
    }

    std::atomic<bool> running{true};
    std::thread tun_thread([&]() {
        uint8_t ip_buf[1600];
        while (running) {
            ssize_t n = read(tun_fd, ip_buf, sizeof(ip_buf));
            if (n > 0) {
                uint8_t mcs = (engine.last_snr < 12) ? 0 : 3;
                engine.send_frame(PKT_IP_TUNNEL, ip_buf, n, mcs);
            }
        }
    });

    uint32_t seq = 0;
    uint8_t target_chan = engine.current_chan.load();
    int announce_cnt = 0;
    size_t rdv_idx = 0;
    int64_t last_print_ms = 0, last_rdv_ms = 0;

    while (running) {
        int64_t now     = RadioEngine::now_ms();
        int64_t silence = now - engine.last_rx_ms;

        if (is_master) {
            if (announce_cnt > 0) {
                if (--announce_cnt == 0) engine.switch_channel(target_chan);
            } else if (silence > 3000) {
                target_chan = CHAN_2G;
                engine.switch_channel(target_chan);
            } else if (silence > 250 || engine.last_snr < 11) {
                target_chan  = engine.micro_scan();
                announce_cnt = 4;
            }
        } else if (silence > 500 && (now - last_rdv_ms) >= 500) {
            last_rdv_ms = now;
            engine.switch_channel(RDV_CHANS[rdv_idx++ % RDV_CHANS.size()]);
        }

        HeartbeatMsg hb{HB_MAGIC, seq++, engine.current_chan.load(), target_chan,
                        engine.last_rssi.load(), engine.last_snr.load()};
        engine.send_frame(PKT_HEARTBEAT, &hb, sizeof(hb), 0);

        if (now - last_print_ms >= 1000) {
            last_print_ms = now;
            const char* state = (silence < 250) ? "OK   " : "PERTE";
            std::fprintf(console_out,
                "\r[%s] CH:%d | Local RSSI:%ddBm SNR:%ddB | Peer RSSI:%ddBm SNR:%ddB   ",
                state, engine.current_chan.load(),
                engine.last_rssi.load(), engine.last_snr.load(),
                engine.remote_rssi.load(), engine.remote_snr.load());
            std::fflush(console_out);
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }

    tun_thread.join();
    return 0;
}

