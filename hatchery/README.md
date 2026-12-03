Turns the badge into a wireless speaker. Play to it from an iPhone, iPad or Mac
over AirPlay, from any phone over Bluetooth, or from a Sendspin server such as
Music Assistant. The screen shows what is playing, with cover art.

- AirPlay 2 and AirPlay 1, with metadata and cover art
- Bluetooth (SBC and AAC); confirm pairing with A, refuse with B
- Sendspin (experimental), off until switched on in the settings
- An equaliser, the output channel, the speaker name, Wi-Fi and Bluetooth on or
  off, all in the settings menu (Menu button)
- A web page for the same settings at the badge's IP address

Buttons: joystick up/down for volume, left/right to skip, A or joystick press
to play/pause, B to mute, Menu for the settings, Home back to the launcher.
Hold the badge upside down and the screen and joystick turn with it.

The app uses the Wi-Fi network the launcher is set up for. WPA2-Enterprise
networks (such as the event network) are not supported: without a usable
network the badge opens an access point, MCH2022-AirPlay, with a setup page at
http://192.168.4.1.

Source, documentation and issues:
https://github.com/johndekroon/MCH2022-Airplay-Streamer

GPL-3.0-or-later. Based on airplay-esp32 by Rémi Bouteiller. Not affiliated
with Apple; AirPlay is a trademark of Apple Inc.
