Version 0.1.13
- Waterfall added
- Minor details in the web interface

Version 0.1.12
- Add decoder iMet-54 / iMet-50
- rs41mod: kill timers, battery capacity, temperatures, sonde status and more
- cf06ht03mod: no more wrong serial numbers
- Fixed channels via whitelist (like dxlAPRS)
- Whitelist and blacklist: edit as channel list, applied without restart
- Missing speed, heading and climb rate are calculated
- Radiosonde list: date and subtype, more details per sonde
- Radar: auto range, terrain horizon, maximize button
- Config form for station, decoders and login
- Spectrum markers: blue = fixed, red = detected, green = decoding

Version 0.1.11
- The web interface will notify you when an update is available.
- Windsond S1 decoder tested with a real radiosonde.
- Bug fixed (S1 Decoder)
- More information is sent to wettersonde.net (RS41: Mainboard, Firmware and TX-Power)

Version 0.1.10 
- Optionally, you can use a GPS receiver
- Your location is displayed on the map
- Bug fixed
  
Version 0.1.09 
- Please install... sudo apt install libcurl4-openssl-dev
- Bug fixed uploader (timing problem)
  
Version 0.1.08
- Bug fixed

Version 0.1.07
- RS41-SGM data are reported to wettersonde.net
- Bugs fixed
  
Version 0.1.06
- Decoding tx power from RS41
- Decoding aux from ozone
- Add Map to the webinterface with Prediction
- Decoders for S1 and RD41 tested live.

Version 0.1.05
- The config.ini, blacklist.txt, and whitelist.txt files can be edited via the web interface
- Several changes to the web interface
- Add update button to the web interface
- Azimuth and elevation angles added for aprsmap
- Add decoder Meteosis MTS01
- Add decoder MP3-H1 / MRZ-N1
- Add decoder Aerospace Newsky CF-06AH / Huayuntianyi HT03G-1U (GTH3)
  
Version 0.1.04
 - Many changes to the web interface
 - Add radar in the webinterface
 - Add more information about a radisonde
 - Add udp-out for aprsmap or udpgate4
 - Add dropsonde decoder
 - Add rs92 decoder
 - Add lms6 decoder
   
Version 0.1.03
  - Fixed a bug in the scanner logic
  - Add CPU Load in the webInterface
  - Add version in the webInterface
    
Version 0.1.02
  - Add Multichannel (two rtl-sdr or more)
  - Webinterface login
  - JSON udp upload
  - Selectable decoder
  - Add APRS-Client
  - Webinterface Day-and night design
