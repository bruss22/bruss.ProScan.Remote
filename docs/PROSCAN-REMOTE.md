# bruss.ProScan.Remote

Version **1.0.0** connects a RockBase NM-CYD-C5 to a ProScan 24.15 RSOIP server for an SDS200. It sends the Monitor Mode greeting and displays department, channel, receive state, signal, frequency, and talkgroup from `PS30`. The bottom row has volume down, mute, volume up, and Display. Tap Display to open Day, Night, Dim, and Bright. Day uses white text and yellow highlights on black. Night uses cyan on black. The device saves display mode and brightness across restarts. Department and channel names use the largest bold size that fits.

## Build and upload

Run from the SquachWatch checkout. Substitute the CH340 port if Windows assigns a port other than `COM5`.

```powershell
$env:PYTHONIOENCODING = 'utf-8'
pio run -e proscan-remote
pio run -e proscan-remote -t upload --upload-port COM5
```

Use `proscan-vpn-probe` in both commands for the build with experimental Away VPN support.

The standard PlatformIO upload writes the individual images and preserves the NVS region. The target inherits the NM-CYD-C5 board, partition table, Arduino variant and TFT_eSPI C5 port. It builds the ProScan client and the upstream touch calibration module. Touch and display share the TFT_eSPI SPI bus. Audio uses I2S PDM with DMA on GPIO26 to feed the board’s filtered speaker amplifier input.

## Configure the device

1. Complete the five-target calibration if the touchscreen prompts for it.
2. A fresh device opens **Settings → Network**. Enter the Wi-Fi name, Wi-Fi password if required, and ProScan server and port under Home or Away. The client waits for the Wi-Fi name and ProScan endpoint before joining that network.
3. For USB setup, close any serial monitor and run `python tools/proscan_setup.py --port COM5 --profile home` using Python with `pyserial` installed. To configure your travel hotspot, run the helper again with `--profile away`. The helper prompts for the server unless you pass `--server HOST:PORT`.
4. Look for the green **P** dot. Saved settings are applied on boot and the client retries Wi-Fi and ProScan connections automatically.

The board tries Home first and falls back to Away. While on Away it checks the last known Home channel every 12 seconds, defaulting to channel 36 before the first Home connection. The top bar shows SSID, ProScan and VPN status, and the active Home or Away profile. Existing single-profile settings are loaded as Home. To provision via the USB serial terminal at 115200 baud, send `profile home` or `profile away`, then `ssid NAME`, `password VALUE`, `server HOST:PORT` and `save`, each terminated by a newline. Use `profiles` to check each endpoint and whether Wi-Fi is configured. Use `calibrate` to reopen touchscreen calibration.

Tap the **Home/Away** field to choose **Auto**, **Home**, or **Away**. Manual selection holds that profile until you select Auto or restart the board. The USB serial commands `use auto`, `use home`, and `use away` apply the same selection.

Tap the top-left gear and open **Network**. Tap any Home or Away row to edit the SSID, Wi-Fi password, or ProScan `host:port`. Under **Away**, tap **VPN** to enable or disable it. Enabling it reveals editable **Gateway** and **IKEv2 shared key** rows. The Away ProScan endpoint must use IPv4 while VPN is enabled. The gateway accepts a DNS name or IPv4 address. The keyboard supports lowercase, uppercase, symbols, space, and delete. Password and key editors start blank and mask input. Use **Save** to replace a credential, or **Back** to keep the existing value. Editing an Away VPN setting while on Away restarts the connection.

The **Proposals** button in the Away settings shows the firmware's IKE_SA_INIT and initial Child SA proposals, including the supported DH group. The page is read-only.

Wi-Fi band selection is automatic by default. Local installations can set `PROSCAN_HOME_5GHZ_SSID` and `PROSCAN_AWAY_24GHZ_SSID` in the Git-ignored `include/proscan_defaults.local.h` to pin named networks. Auto still uses both bands while on Away to look for Home. The serial console reports the joined channel.

Use `status` to check that display updates and PCM samples are advancing. Link state `3` is Monitor Mode. `reconnect` restarts the ProScan TCP session using the saved endpoint. To check sound at the speaker, connect a passive speaker to `SPEAK` and listen during an active voice transmission with mute off.

## VPN compatibility probe

The separate `proscan-vpn-probe` build accepts `vpn-probe` over USB after Wi-Fi connects. It sends one unauthenticated `IKE_SA_INIT` request to the configured VPN gateway and checks the reply for the proposed suite and NAT-detection notifications.

With `proscan-vpn-probe` the Home connection goes directly to ProScan. With VPN enabled, Away authenticates the IKEv2 gateway using a pre-shared key, requests an IPv4 address via Mode Config, and uses the negotiated ESP Child SA for the configured ProScan IPv4 endpoint. The VPN dot is green while the Child SA and virtual interface are active. The ProScan dot turns green when Monitor Mode starts. The build restarts the VPN after loss of protected traffic. In-session rekeying is pending.

The shared key entered through Settings is saved as derived IKE authentication material and overrides the built-in key. Run `python tools/proscan_vpn_auth.py --write-key-header` to prepare a built-in key before building `proscan-vpn-probe`. The helper writes IKE authentication material to `include/proscan_vpn_secret.local.h`, which Git ignores. Treat the file and resulting firmware image as credentials. To test a key for a single power cycle, run `python tools/proscan_vpn_auth.py --port COM5` while on Away Wi-Fi.

## Capture replay

Build `test/proscan_capture_replay.cpp` and `src/proscan/rsoip.cpp` as C++20 with `src/proscan` on the include path. Pass the reassembled server-to-client TCP stream, expected `PS30` count and expected audio-message count to the executable. For `port5000.pcap` use TCP stream 47 and counts 41 and 139. For `port50002mins.pcap` use TCP stream 0 and counts 1306 and 4417. The test splits each stream at five read sizes and checks that the capture produces 22,050 Hz mono PCM from 16 kbps MP3.

The upstream SquachWatch code is distributed under the repository’s GPL-3.0 license. The bundled [minimp3](https://github.com/lieff/minimp3/tree/48e3a085f0e1a99446b34614e1e7f17f09dc2e82) decoder includes its CC0 1.0 license in `src/proscan/vendor/minimp3`.
