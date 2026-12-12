Ce qui reste à traiter
Le retune master s'est dégradé. 20 % des hops dépassent 2,2 ms et 10 % dépassent 4 ms. Résultat :
la phase médiane de TX est de 6,1 ms ;
19 % des balises partent après 3,5 ms ;
242 slots saturent les 8 paquets ;
il y a 64 écarts TX supérieurs à 2 ms (max 12,5 ms).

Cela ressemble toujours à de la contention USB, sans que je puisse l'affirmer. C'est le prochain levier, bien plus rentable que de jouer sur les délais.

Un outlier de latence USB a décalé l'ancre de 1,4 ms. La balise du slot 380 est arrivée 2,8 ms trop tard, le tracker a avancé l'ancre de la moitié de l'erreur, et il a fallu environ 400 ms pour revenir à la normale. Aucune perte ici, mais la marge est faible. Il suffirait de ne pas bouger l'ancre au premier écart supérieur à 2,5 ms et d'attendre la confirmation du suivant.
La dérive quasi nulle ne stresse pas le tracker. −0,7 ppm laisse penser que les deux horloges sont très proches, voire de même source. Avec un vrai écart de quartz (±40 ppm), le tracker devrait suffire (environ 3 µs de dérive par balise), mais un run de 5 minutes ou plus sur deux machines distinctes le confirmerait.

Veux-tu un second patch pour le point 1 (désactiver le thread RX côté master, SCHED_FIFO et affinage CPU, avec option pour comparer) et le point 2 (rejet de l'outlier) ? Je peux y ajouter kMaxPacketsPerSlot à 12.

/*****************************************************************************/


















FHSS sur les 38 canaux 20 MHz 2,4 GHz + 5 GHz, STBC + SGI, Heartbeat et traces de réglages, 
faire sur tous les cannaux de la bande avant de changer de bande
openipc libdevourer.a jaguar1 0b05:17d2

• Synchronisation TX / RX sans échange de table : 
  L'émetteur et le récepteur partagent une clé secrète de 128 bits (k0, k1) et dérivent 
  la séquence du cycle courant à partir de l'index de cycle (cycle_id).
• Anti-collision inter-cycles : 
  En injectant cycle_id et band_id dans SipHash, l'ordre des canaux change intégralement à 
  chaque tour tout en éliminant toute transition entre bandes pendant les 13 premiers slots puis les 25 suivants.

Saut de garde (chasse active) consiste à faire balayer activement le récepteur (RX) 
à contre-courant du cycle de l'émetteur (TX) afin de provoquer une intersection statistique rapide, 
tout en restant strictement à l'intérieur d'une seule bande (FastRetune en ~1,5 ms) avant de basculer de bande si rien n'est détecté.

IRadio.h
RxPacket.h


Coté TX (./fhss_jaguar1 tx) : Un thread léger écoute en boucle non bloquante sur le port UDP 5000 (où gst-launch-1.0 ... udpsink envoie ses paquets RTP H.265). 
Dès que le Heartbeat de synchronisation est émis sur le slot courant (hors slots de transition lente 0, 1, 13, 14), 
le TX vide la file d'attente UDP et injecte les paquets RTP en MCS 4 (16-QAM 3/4, 20 MHz, STBC + SGI, ~21,7 Mbps PHY) 
afin d'absorber largement les 3 Mbps vidéo et le temps mort des bascules inter-bandes (~240 ms).


protéger le flux vidéo H.265 contre les paquets perdus durant les transitions de bande (~240 ms toutes les 760 ms),

gst-launch-1.0 \
  videotestsrc is-live=true ! \
  video/x-raw,format=I420,width=1280,height=720,framerate=30/1 ! \
  x265enc tune=zerolatency speed-preset=ultrafast bitrate=3000 key-int-max=30 \
    option-string="open-gop=0:scenecut=0:bframes=0:repeat-headers=1:vbv-maxrate=3000:vbv-bufsize=450" ! \
  rtph265pay config-interval=1 mtu=1400 ! \
  udpsink host=127.0.0.1 port=5000 sync=false async=false

gst-launch-1.0 \
  udpsrc port=5000 caps="application/x-rtp,media=video,clock-rate=90000,encoding-name=H265,payload=96" ! \
#  rtpjitterbuffer latency=20 drop-on-latency=true ! \
  rtph265depay ! \
  h265parse ! \
  avdec_h265 ! \
  autovideosink sync=false





/*****************************************************************************/

link.cpp
jammer.cpp

/*****************************************************************************/
master
sudo socat TUN:10.0.0.1/24,tun-name=tun0,iff-no-pi,up UDP4-DATAGRAM:127.0.0.1:5602,bind=127.0.0.1:5603

slave
sudo socat TUN:10.0.0.2/24,tun-name=tun0,iff-no-pi,up UDP4-DATAGRAM:127.0.0.1:5602,bind=127.0.0.1:5603

sudo ip link set dev tun0 mtu 1350
ping -i 0.05 10.0.0.2
ssh ppr@10.0.0.2


/*****************************************************************************/
gst-launch-1.0 -v videotestsrc is-live=true pattern=ball ! \
  video/x-raw,width=640,height=480,framerate=30/1 ! \

gst-launch-1.0 v4l2src device=/dev/video0 ! \
  video/x-raw,format=YUY2,width=640,height=480,framerate=30/1 ! \

  videoconvert ! video/x-raw,format=I420 ! \
  x265enc tune=zerolatency bitrate=2000 speed-preset=ultrafast key-int-max=30 \
    option-string=\"keyint=30:repeat-headers=1:bframes=0:scenecut=0:vbv-maxrate=2000:vbv-bufsize=500\" ! \
  rtph265pay config-interval=1 mtu=1350 aggregate-mode=zero-latency ! \
  udpsink host=127.0.0.1 port=5600 sync=false



gst-launch-1.0 udpsrc uri=udp://127.0.0.1:5601 \
    caps=\"application/x-rtp,media=video,clock-rate=90000,encoding-name=H265,payload=96\" ! \
  rtpjitterbuffer latency=50 ! \
  rtph265depay ! h265parse ! avdec_h265 ! \
  videoconvert ! \

  autovideosink sync=false

  fpsdisplaysink text-overlay=true sync=false
