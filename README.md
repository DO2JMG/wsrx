<img width="680" height="330" alt="wsrx-install" src="https://github.com/user-attachments/assets/349881bf-553a-4b36-8749-e6865e4c351b" />
## wsrx Radiosonde decoder, monitoring, scan and decoder status

With wsrx, you can send radiosonde telemetry to wettersonde.net via API. Radiosondes are automatically detected by the scanner.

The software is still under development, and there may still be some bugs.

The decoders were developed by rs1729, and the open-source code can be found on GitHub (https://github.com/rs1729/RS). Many thanks to him for his great work.

What this software can do!

- Send data to wettersonde.net via API
- Send data to radiosondy.info or similar sites via APRS.
- Send data via AXUDP to aprsmap or udpgate4
- Use radar to locate radiosondes in the sky
- List of all detected radiosondes
- Detailed information on each radiosonde
- The entire radiosonde frequency range is scanned
- Radiosondes are automatically detected
- Simultaneous decoding of multiple radiosondes
- Report RS41-SGM to wettersonde.net

<img width="1157" height="711" alt="screen" src="https://github.com/user-attachments/assets/020529b4-bceb-4c48-ac5e-5314d9d2835e" />

<img style="display: inline-block;" height="384" alt="screen1" src="https://github.com/user-attachments/assets/7c89d38e-161f-4f4d-b570-6c0ab3f717d6" />

<img style="display: inline-block;" height="350" alt="screen2" src="https://github.com/user-attachments/assets/70fe3526-ae64-4f2b-879f-f91358f04056" />

<img width="1155" height="663" alt="screen" src="https://github.com/user-attachments/assets/b63f458a-c236-4edd-b573-82482765a05c" />

<p>&nbsp;</p>

## Radiosonde Support Matrix

| Manufacturer | Model              | Position | Temperature | Humidity | Pressure         |
|--------------|--------------------|:--------:|:-----------:|:--------:|:-----------------|
| Vaisala      | RS41-SG/SGP SGPE/SGE     | ✅       | ✅          | ✅       | ✅ (for -SGP)    |
| Vaisala      | RS92-SG/SGP      | ✅       | ✅          | ✅       | ✅ (for -SGP)    |
| Vaisala      | RD41/RD94      | ✅       | ✅          | ✅       | ✅    |
| Graw         | DFM09/17        | ✅       | ✅          | ❌       | ❌               |
| Meteomodem   | M10                | ✅       | ✅          | ✅       | Not Sent         |
| Meteomodem   | M20                | ✅       | ✅          | ✅       | ✅        |
| InterMet     | iMet-4             | ✅       | ✅          | ✅       | ✅               |
| Meisei       | iMS-100    | ✅       | ✅          | ✅       | ❌               |
| Meteolabor   | SRS-C50      | ✅       | ✅          | ✅       | ❌               |
| Windsond     | S1            | ✅       | ✅          | ✅       | ✅               |
| Lockheed Martin | LMS6      | ✅       | ❌          | ❌       | ❌               |
| Meteo-Radiy | MP3-H1 (MRZ-N1) | ✅ | ✅ | ✅ | Not Sent |
| Meteosis | MTS01 | ✅ | ✅ | Not Sent | Not Sent |
| Aerospace Newsky | CF-06-AH | ✅ | Not Sent | Not Sent | Not Sent |
| Huayuntianyi | HT03G-1U (GTH3) | ✅ | ✅ | ✅ | ✅ |

<p>&nbsp;</p>

## Table of Contents
- [Hardware required](#hardware-required)
- [Requirements](#requirements)
- [Installing wsrx](#installing-wsrx)
- [Configuring wsrx](#configuring-wsrx)
- [Starting wsrx and the web interface](#starting-wsrx-and-the-web-interface)
- [Installing KA9Q Radio](#installing-ka9q-radio)
- [Configuring KA9Q for Airspy Mini](#configuring-ka9q-for-airspy-mini)
- [Optional: systemd service files](#optional-systemd-service-files)
- [Optional: APRS Upload](#optional-aprs-upload)
- [Optional: GPS Position](#optional-gps-position)

![Uploading wsrx-in<svg xmlns="http://www.w3.org/2000/svg" width="680" height="330" viewBox="0 0 680 330" role="img" aria-labelledby="t d">
  <title id="t">wsrx installation order</title>
  <desc id="d">Required, in this order: 1. Packages (incl. SDR drivers), 2. KA9Q radio (start radiod service), 3. wsrx + decoder (edit config.ini). Optional, any order after step 3: APRS client, GPS position, autostart.</desc>
  <defs>
    <marker id="arrow" viewBox="0 0 10 10" refX="8" refY="5" markerWidth="7" markerHeight="7" orient="auto">
      <path d="M2 1L8 5L2 9" fill="none" stroke="#476894" stroke-width="1.6" stroke-linecap="round" stroke-linejoin="round"/>
    </marker>
  </defs>
  <style>
    text { font-family: Arial, Helvetica, sans-serif; }
    .h { fill: #cddbee; font-size: 16px; font-weight: bold; }
    .title { fill: #cddbee; font-size: 16px; font-weight: bold; }
    .sub { fill: #476894; font-size: 13px; }
    .opt-title { fill: #9ca8b8; font-size: 16px; font-weight: bold; }
    .box { fill: #0c1828; stroke: #1d3657; stroke-width: 1.5; }
    .opt { fill: #0c1828; stroke: #385479; stroke-width: 1.5; stroke-dasharray: 6 4; }
  </style>

  <rect width="680" height="330" rx="8" fill="#050c14"/>

  <text class="h" x="40" y="44">Required – install in this order</text>

  <rect class="box" x="40" y="62" width="170" height="74" rx="4"/>
  <text class="title" x="125" y="93" text-anchor="middle">1. Packages</text>
  <text class="sub" x="125" y="116" text-anchor="middle">incl. SDR drivers</text>

  <line x1="214" y1="99" x2="250" y2="99" stroke="#476894" stroke-width="2" marker-end="url(#arrow)"/>

  <rect class="box" x="255" y="62" width="170" height="74" rx="4"/>
  <text class="title" x="340" y="93" text-anchor="middle">2. KA9Q radio</text>
  <text class="sub" x="340" y="116" text-anchor="middle">start radiod service</text>

  <line x1="429" y1="99" x2="465" y2="99" stroke="#476894" stroke-width="2" marker-end="url(#arrow)"/>

  <rect class="box" x="470" y="62" width="170" height="74" rx="4"/>
  <text class="title" x="555" y="93" text-anchor="middle">3. wsrx + decoder</text>
  <text class="sub" x="555" y="116" text-anchor="middle">edit config.ini</text>

  <text class="h" x="40" y="194">Optional – any order, after step 3</text>

  <rect class="opt" x="40" y="212" width="170" height="74" rx="4"/>
  <text class="opt-title" x="125" y="243" text-anchor="middle">APRS client</text>
  <text class="sub" x="125" y="266" text-anchor="middle">aprs.ini, passcode</text>

  <rect class="opt" x="255" y="212" width="170" height="74" rx="4"/>
  <text class="opt-title" x="340" y="243" text-anchor="middle">GPS position</text>
  <text class="sub" x="340" y="266" text-anchor="middle">user in dialout group</text>

  <rect class="opt" x="470" y="212" width="170" height="74" rx="4"/>
  <text class="opt-title" x="555" y="243" text-anchor="middle">Autostart</text>
  <text class="sub" x="555" y="266" text-anchor="middle">systemd services</text>
</svg>
stall.svg…]()





### Hardware required

- Raspberry PI 4
- Airspy mini or SDR-Play or RTL-SDR

<p>&nbsp;</p>

This guide installs KA9Q Radio, the wsrx radiosonde receiver software and the required decoder programs. wsrx uses KA9Q as SDR backend and expects all decoder binaries in the decoder subdirectory next to the wsrx application.

## Requirements

The installation is intended for Linux systems such as Raspberry Pi OS, Debian or Ubuntu with an Airspy Mini receiver. Run the commands as a user with sudo rights.

```
sudo apt update
sudo apt install -y avahi-utils build-essential make gcc g++ git wget unzip rsync time \
  libairspy-dev libairspyhf-dev libavahi-client-dev libbsd-dev libfftw3-dev \
  libhackrf-dev libiniparser-dev libncurses5-dev libopus-dev librtlsdr-dev \
  libusb-1.0-0-dev libusb-dev portaudio19-dev libasound2-dev libogg-dev \
  uuid-dev libsamplerate-dev

sudo apt install -y curl
sudo apt install libcurl4-openssl-dev
```

## Installing wsrx

```
cd $home

git clone https://github.com/DO2JMG/wsrx.git

cd ~/wsrx

make clean
make

cd decoder
make clean
make
```

## Configuring wsrx

```
cd ~/wsrx
nano config.ini
```

Change your call sign and your coordinates. The call sign does not have to be an amateur radio call sign.

```
[station]
callsign = NOCALL
lat = 52.123456
lon = 8.123456
alt = 100
```

Make the executables and start scripts executable:

```
cd ~/wsrx
chmod +x wsrx.sh
chmod +x update.sh
```

## Starting wsrx and the web interface

> [!WARNING]
> KA9Q must be fully installed before wsrx is started.

Start wsrx manually:

```
cd ~/wsrx
./wsrx.sh 
```

Stop wsrx manually:

```
cd ~/wsrx
./wsrx.sh stop
```

The web interface listens on port 8073 by default. Open it in your browser with the IP address of your receiver, for example:

```
http://receiver-ip-address:8073/
```

Update wsrx:

```
cd ~/wsrx
./update.sh
```

Automatically delete radiosondes that are older than 24 hours. Add a cronjob.

```
crontab -e
```


```
0 * * * * find /home/<username>/wsrx/logs/sondes -name "*.json" -mtime +1 -delete
0 3 * * * truncate -s 0 /home/<username>/wsrx/logs/wsrx.log
```

<br><br>

## Installing KA9Q Radio

KA9Q Radio is used as the SDR backend. The example below builds KA9Q from source and installs it system-wide.

```
cd ~
git clone https://github.com/ka9q/ka9q-radio.git
cd ka9q-radio
git checkout e1224dcd1991637ba8e1caa68cd802e1b22933de
make -j$(nproc)
sudo make install
```

Add your user to the radio group and log out/in afterwards:

```
sudo usermod -aG radio $(whoami)
```

For best performance, create FFTW wisdom for the Airspy Mini. This can take a long time.

```
cd /etc/fftw
sudo fftwf-wisdom -v -T 1 -o nwisdom rof300000 cob2400 cob1250 cob1202 cob1200
sudo cp -i nwisdom wisdomf
```

## Configuring KA9Q for Airspy Mini



Create a udev rule for Airspy

```
echo 'SUBSYSTEM=="usb", ATTR{idVendor}=="1d50", ATTR{idProduct}=="60a1", GROUP="radio", MODE="0660"' | sudo tee /etc/udev/rules.d/52-airspy-radio.rules
```

Create the KA9Q radiod configuration:

```
sudo nano /etc/radio/radiod@wettersonde_rx.conf
```

```
[global]
hardware = airspy
mode = fm
status = wettersonde.local
iface = lo
ttl = 0
data = wettersonde-pcm.local

[airspy]
device = airspy
description = "wettersonde_rx"
frequency = 406m6
samprate = 20000000

[manual-400]
freq = 0
ttl = 0
```

Enable and start KA9Q:

```
sudo systemctl daemon-reload
sudo systemctl enable radiod@wettersonde_rx
sudo systemctl start radiod@wettersonde_rx
```

Check if KA9Q is running:

```
systemctl status radiod@wettersonde_rx --no-pager
avahi-browse -art | grep -E "wettersonde|ka9q|pcm"
```

## Optional: systemd service files

The included start scripts already write log files into the wsrx directory. If you want wsrx and the web interface to start automatically after boot, create these systemd services.

```
sudo nano /etc/systemd/system/wsrx.service
```

Chance ```<username>``` to your username

```
[Unit]
Description=wsrx radiosonde receiver
After=network-online.target radiod@wettersonde_rx.service
Wants=network-online.target radiod@wettersonde_rx.service

[Service]
Type=forking
WorkingDirectory=/home/<username>/wsrx
ExecStart=/home/<username>/wsrx/wsrx.sh start
ExecStop=/home/<username>/wsrx/wsrx.sh stop
Restart=always
RestartSec=10

[Install]
WantedBy=multi-user.target
```

Enable and start both services:

```
sudo systemctl daemon-reload
sudo systemctl enable wsrx.service 
sudo systemctl start wsrx.service 
```

Show logs:

```
cd ~/wsrx
tail -f logs/wsrx.log
tail -f logs/wsrx-web.log
```

## Optional: APRS Upload

Optionally, you can also use an APRS client to send data to an APRS server. The APRS client is located in the aprs subdirectory.

```
cd ~/wsrx/aprs
make clean
make
```

You need to configure your APRS client in the aprs.ini file.

Change your call sign and your coordinates. You'll need to set a passcode for your call sign. 

```
cd ~/wsrx/aprs
nano aprs.ini
```

Starting and stopping the APRS client

```
cd ~/wsrx/aprs
./aprs.sh start
./aprs.sh stop
```

## Optional: GPS Position

You can use this tool to retrieve your location from a GPS device. WSRX then displays it on the map and sends it to wettersonde.net.

```
cd ~/wsrx/gps
make clean
make
```

Change the ```DEVICE``` and ```BAUD``` settings.

```
cd ~/wsrx/gps
nano wsrxgps
```

To read the GPS receiver without root privileges, add your user to the `dialout` group:

```
sudo usermod -aG dialout $USER
```

Log out and back in (or reboot) for the change to take effect. Verify with `groups`; `dialout` should be listed.

Starting and stopping the GPS client

```
cd ~/wsrx/gps
./wsrxgps.sh start
./wsrxgps.sh stop
```
