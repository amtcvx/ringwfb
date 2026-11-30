/*

g++ -std=c++20 -O3 fpv_main.cpp -I../devourer/src ../devourer/build/libdevourer.a -lusb-1.0 -lpthread -o fpv

*/
#include "fpv_common.hpp"

void handle_rx_packet(RadioContext& ctx, const Packet& pkt, bool is_master) {
    const size_t min_len = sizeof(IEEE80211_HDR) + sizeof(FpvHeader);
    if (pkt.Data.size() < min_len) return;

    const auto* fhdr = reinterpret_cast<const FpvHeader*>(pkt.Data.data() + sizeof(IEEE80211_HDR));
    if (fhdr->magic != FPV_MAGIC) return;

    ctx.last_rx_time = steady_clock::now();

    // Lecture RSSI / SNR sur les 2 antennes (MIMO 2x2 de l'ASUS 0b05:17d2)
    uint8_t raw_rssi = std::max(pkt.RxAtrib.rssi[0], pkt.RxAtrib.rssi[1]);
    int8_t  hw_rssi  = (raw_rssi > 100) ? static_cast<int8_t>(raw_rssi)
                                        : static_cast<int8_t>(raw_rssi) - 100;
    int8_t  hw_snr   = static_cast<int8_t>(std::max(pkt.RxAtrib.snr[0], pkt.RxAtrib.snr[1]));

    if (!is_master) {
        // --- RECEPTION ESCLAVE (STATION SOL) ---
        static uint16_t last_seq = 0;
        static uint32_t rx_cnt = 0, lost_cnt = 0;

        if (fhdr->type == PKT_VIDEO) {
            uint16_t seq = ntohs(fhdr->seq);
            if (last_seq != 0 && seq > last_seq + 1) {
                lost_cnt += (seq - last_seq - 1);
            }
            last_seq = seq;
            rx_cnt++;

            ctx.last_rssi = (ctx.last_rssi * 3 + hw_rssi) / 4;
            ctx.last_snr  = (ctx.last_snr * 3 + hw_snr) / 4;

            if (rx_cnt + lost_cnt >= 25) {
                ctx.last_loss = static_cast<uint8_t>((lost_cnt * 100) / (rx_cnt + lost_cnt));
                rx_cnt = lost_cnt = 0;
            }

            // Envoi immédiat du paquet RTP vers GStreamer (UDP 5600)
            const uint8_t* rtp_ptr = pkt.Data.data() + min_len;
            size_t rtp_len = pkt.Data.size() - min_len;
            sendto(ctx.udp_sock, rtp_ptr, rtp_len, 0,
                   reinterpret_cast<sockaddr*>(&ctx.ground_addr), sizeof(ctx.ground_addr));
        }
        else if (fhdr->type == PKT_PROBE) {
            ctx.pending_probe_ch.store(fhdr->channel);
        }
        else if (fhdr->type == PKT_HOP) {
            if (fhdr->channel != ctx.active_ch.load()) {
                ctx.pending_ch.store(fhdr->channel);
            }
        }
    } else {
        // --- RECEPTION MAITRE (RETOUR TELEMETRIE ESCLAVE) ---
        if (fhdr->type == PKT_TELEMETRY) {
            uint8_t ch = fhdr->channel;
            for (auto& c : ctx.channels) {
                if (c.ch == ch) {
                    c.rssi  = fhdr->rssi;
                    c.snr   = fhdr->snr;
                    c.score = RadioContext::compute_score(c.ch, c.rssi, c.snr);
                    c.last_update = steady_clock::now();
                }
            }
            if (ch == ctx.active_ch.load()) {
                ctx.last_rssi = fhdr->rssi;
                ctx.last_snr  = fhdr->snr;
                ctx.last_loss = fhdr->loss_pct;
            }
        }
    }
}

void run_master_loop(RadioContext& ctx) {
    uint8_t buf[2048];
    uint16_t seq = 0;
    size_t probe_idx = 0;

    uint64_t udp_rx_count   = 0;
    uint64_t radio_tx_count = 0;

    auto last_probe  = steady_clock::now();
    auto last_hop    = steady_clock::now();
    auto last_beacon = steady_clock::now();
    auto last_stat   = steady_clock::now();

    std::cout << "[MAITRE] En attente du flux UDP GStreamer sur le port " << UDP_PORT
              << " (Canal actif: " << (int)ctx.active_ch.load() << ")..." << std::endl;

    while (ctx.running) {
        auto now = steady_clock::now();
        ssize_t len = recv(ctx.udp_sock, buf, sizeof(buf), 0);

        if (len > 0) {
            udp_rx_count++;
            ctx.send_frame(PKT_VIDEO, ++seq, ctx.active_ch, 0, 0, 0, buf, len);
            radio_tx_count++;

            // Détection fin d'image RTP (bit Marker) -> fenêtre libre pour sonde
            bool end_of_frame = (len >= 2 && (buf[1] & 0x80));
            // Sonde UNIQUEMENT si la qualité commence à baisser (RSSI < -76 ou SNR < 14) et uniquement en 5 GHz
            bool link_degrading = (ctx.last_rssi < -76 || ctx.last_snr < 14);
            if (end_of_frame && link_degrading && duration_cast<seconds>(now - last_probe).count() >= 4) {
              // On ne sonde que les canaux 5 GHz (index 3 à 7) via FastRetune (1 ms)
              uint8_t cand_ch = ctx.channels[3 + (probe_idx++ % 5)].ch;
              if (cand_ch != ctx.active_ch) {
                uint8_t prev = ctx.active_ch;
                ctx.send_frame(PKT_PROBE, seq, cand_ch, 0, 0, 0, nullptr, 0);
                ctx.set_channel(cand_ch);
                std::this_thread::sleep_for(milliseconds(8));
                ctx.set_channel(prev);
                radio_tx_count++;
              }
              last_probe = now;
            }

            // Basculement automatique si RSSI / SNR / Pertes dégradés
            if (duration_cast<seconds>(now - last_hop).count() >= 4 &&
                (ctx.last_rssi < -82 || ctx.last_snr < 10 || ctx.last_loss > 15)) {

                auto best_it = std::max_element(ctx.channels.begin(), ctx.channels.end(),
                    [](const ChannelScore& a, const ChannelScore& b) { return a.score < b.score; });

                if (best_it != ctx.channels.end() && best_it->ch != ctx.active_ch) {
                    uint8_t target = best_it->ch;
                    std::cout << "[MAITRE] >>> BASCULE vers meilleur canal: " << (int)target
                              << " (Score=" << best_it->score << ")" << std::endl;
                    for (int i = 0; i < 4; ++i) {
                        ctx.send_frame(PKT_HOP, seq, target, 0, 0, 0, nullptr, 0);
                        std::this_thread::sleep_for(milliseconds(5));
                        radio_tx_count++;
                    }
                    ctx.set_channel(target);
                    last_hop = now;
                }
            }
        } else {
            // Balise de présence toutes les 200 ms même sans flux GStreamer
            if (duration_cast<milliseconds>(now - last_beacon).count() >= 200) {
                ctx.send_frame(PKT_HOP, seq, ctx.active_ch, 0, 0, 0, nullptr, 0);
                radio_tx_count++;
                last_beacon = now;
            }
            std::this_thread::sleep_for(microseconds(200));
        }

        if (duration_cast<seconds>(now - last_stat).count() >= 1) {
            std::cout << "[MAITRE STAT] CH=" << (int)ctx.active_ch.load()
                      << " | UDP_IN=" << udp_rx_count
                      << " | RADIO_TX=" << radio_tx_count
                      << " | RSSI=" << (int)ctx.last_rssi.load() << " dBm"
                      << " | SNR=" << (int)ctx.last_snr.load() << " dB"
                      << " | LOSS=" << (int)ctx.last_loss.load() << "%" << std::endl;
            last_stat = now;
        }
    }
}
void run_slave_loop(RadioContext& ctx) {
    size_t scan_idx = 0;
    auto last_telem = steady_clock::now();
    auto last_stat  = steady_clock::now();

    std::cout << "[ESCLAVE] En ecoute radio (Canal initial: " << (int)ctx.active_ch.load() << ")..." << std::endl;

    while (ctx.running) {
        auto now = steady_clock::now();

        // 1. Exécution sécurisée d'un ordre de basculement (PKT_HOP)
        uint8_t req_ch = ctx.pending_ch.exchange(0);
        if (req_ch != 0 && req_ch != ctx.active_ch.load()) {
            std::cout << "[ESCLAVE] >>> BASCULE synchronisee vers canal " << (int)req_ch << std::endl;
            ctx.set_channel(req_ch);
        }

        // 2. Exécution sécurisée d'une sonde (PKT_PROBE)
        uint8_t probe_ch = ctx.pending_probe_ch.exchange(0);
        if (probe_ch != 0 && probe_ch != ctx.active_ch.load()) {
            uint8_t prev = ctx.active_ch.load();
            bool same_band = ((prev < 36 && probe_ch < 36) || (prev >= 36 && probe_ch >= 36));
            int probe_ms = same_band ? 15 : 320;

            ctx.set_channel(probe_ch);
            std::this_thread::sleep_for(milliseconds(probe_ms));
            ctx.set_channel(prev);
            ctx.send_frame(PKT_TELEMETRY, 0, probe_ch, ctx.last_rssi, ctx.last_snr, ctx.last_loss, nullptr, 0);
        }

        // 3. Télémétrie toutes les 50 ms ou Scan de recherche si perte de signal > 500 ms
        if (duration_cast<milliseconds>(now - last_telem).count() >= 50) {
            if (duration_cast<milliseconds>(now - ctx.last_rx_time).count() > 500) {
                uint8_t next_ch = ctx.channels[scan_idx++ % ctx.channels.size()].ch;
                ctx.set_channel(next_ch);
                std::this_thread::sleep_for(milliseconds(120));
            } else {
                ctx.send_frame(PKT_TELEMETRY, 0, ctx.active_ch,
                               ctx.last_rssi, ctx.last_snr, ctx.last_loss, nullptr, 0);
            }
            last_telem = now;
        }

        if (duration_cast<seconds>(now - last_stat).count() >= 1) {
            std::cout << "[ESCLAVE STAT] CH=" << (int)ctx.active_ch.load()
                      << " | RSSI=" << (int)ctx.last_rssi.load() << " dBm"
                      << " | SNR=" << (int)ctx.last_snr.load() << " dB"
                      << " | LOSS=" << (int)ctx.last_loss.load() << "%" << std::endl;
            last_stat = now;
        }

        std::this_thread::sleep_for(milliseconds(5));
    }
}

int main(int argc, char** argv) {
    if (argc < 2) {
        std::cerr << "Usage: " << argv[0] << " <master|slave>" << std::endl;
        return 1;
    }
    bool is_master = (std::strcmp(argv[1], "master") == 0);

    RadioContext ctx;
    ctx.udp_sock = socket(AF_INET, SOCK_DGRAM, 0);
    sockaddr_in local_addr{};
    local_addr.sin_family = AF_INET;
    local_addr.sin_addr.s_addr = inet_addr("127.0.0.1");

    if (is_master) {
        local_addr.sin_port = htons(UDP_PORT);
        if (bind(ctx.udp_sock, reinterpret_cast<sockaddr*>(&local_addr), sizeof(local_addr)) < 0) {
            perror("[ERREUR] bind UDP 5600");
            return 1;
        }
        fcntl(ctx.udp_sock, F_SETFL, O_NONBLOCK);
        std::cout << "[OK] Socket UDP 5600 ecoute en mode Master" << std::endl;
    } else {
        ctx.ground_addr.sin_family = AF_INET;
        ctx.ground_addr.sin_addr.s_addr = inet_addr("127.0.0.1");
        ctx.ground_addr.sin_port = htons(UDP_PORT);
        std::cout << "[OK] Socket UDP 5600 prete pour envoi vers GStreamer (Slave)" << std::endl;
    }

    libusb_context* usb_ctx = nullptr;
    libusb_init(&usb_ctx);
    libusb_device_handle* handle = libusb_open_device_with_vid_pid(usb_ctx, USB_VID, USB_PID);
    if (!handle) {
        std::cerr << "[ERREUR] Carte 0b05:17d2 introuvable." << std::endl;
        return 1;
    }
    libusb_set_auto_detach_kernel_driver(handle, 1);
    libusb_claim_interface(handle, 0);

    auto logger = std::make_shared<Logger>();
    WiFiDriver driver(logger);
    ctx.radio = driver.CreateRadio(handle);

    SelectedChannel init_ch{149, 0, CHANNEL_WIDTH_20};

    std::thread rx_thread([&ctx, is_master, init_ch]() {
        ctx.radio->Init([&ctx, is_master](const Packet& p) {
            handle_rx_packet(ctx, p, is_master);
        }, init_ch);
    });

    std::this_thread::sleep_for(milliseconds(1100));

    if (is_master) {
        run_master_loop(ctx);
    } else {
        run_slave_loop(ctx);
    }

    ctx.radio->StopRxLoop();
    if (rx_thread.joinable()) rx_thread.join();
    return 0;
}

