# Wi-Fi and remote access (parked)

Notes from a discussion, 2026-11-26. Nothing here is built. The BLE mesh stays the backbone in every option: Wi-Fi
doesn't come close to Coded PHY on range or power. Everything below is only about how a person without a BLE
browser reaches the mesh.

## Why it's parked

- **iPhone works through Bluefy** (tested on a friend's iPhone, 2026-11-26): found in the App Store, connected
  through the picker, stayed on 1M PHY at a 30 ms interval. That's usable. Bluefy is built around Web Bluetooth,
  so multi-device use should work within Apple's limits; at worst the user picks a new button after moving a
  long way, or carries a button (or any C6) in a pocket and connects to that.
- **Android** has Web Bluetooth in Chrome, so it needs none of this while it has mobile data.
- **Who it would be for:** iPhone users who won't install Bluefy, desktop Firefox and Safari, and Android users
  with no cell coverage (losing mobile data on joining an AP doesn't matter if there was none).

If this is revisited, the likeliest choices are the **pocket C6 gateway** (the best all-rounder) and the **Android
internet relay** (the smoothest for iPhone users). The **moving station on the admin's hotspot** is the best
option with no internet.

## Constraints that apply to every Wi-Fi option

- **Mixed content:** the published page is HTTPS (GitHub Pages) and can't reach `http://` or `ws://` on a local
  IP. So a Wi-Fi page must be served by a button (or the gateway) over plain HTTP, and it talks back over a
  WebSocket carrying the same frames as the GATT characteristic.
- **Two pages:** the GitHub page over HTTPS for BLE (and for setting up and switching Wi-Fi); the copy served by
  the button over HTTP for Wi-Fi. Navigating between them is fine. An HTTP page isn't a secure context: no Web
  Bluetooth, no service worker; localStorage belongs to the address the page was loaded from.
- **HTTP to HTTP** is not mixed content. A WebSocket to another IP isn't subject to CORS (the server sees
  `Origin` and may check it); a `fetch` needs `Access-Control-Allow-Origin` from the button.
- **Android joining an AP with no internet** turns off its mobile internet in practice (the setting to stop it
  wasn't easy to find, so assume other people won't find it). Whether an iPhone keeps cellular on a Wi-Fi with no
  internet is unknown. Never answer iOS's captive-portal probe as "internet OK" (it would route everything over
  the Wi-Fi) or as a portal (it opens the throwaway Captive Network Assistant view).
- **A PWA** installed earlier (while online) gives the HTTPS page offline, so an Android user can still use BLE
  with no coverage; it doesn't help reach `http://` addresses.
- **Flash and RAM:** the page gzipped is about 26 KB; the firmware is 806 KB in a 3 MB app partition; Wi-Fi +
  lwIP + httpd should add roughly 400-600 KB of flash and 60-100 KB of heap (estimates; check the free heap
  first).
- **iPhone hotspot specifics:** clients get 172.20.10.2-14 (a /28). iPhone 12 and later host on 5 GHz unless
  "Maximize Compatibility" is on (Settings > Personal Hotspot, on the same screen as the password; off by
  default); the C6 is 2.4 GHz only, so instructions must name it. New devices join only while "Allow Others to
  Join" is on or the hotspot screen is open (whether it's on by default, and whether a known client can rejoin
  with it off, is untested). There's no per-device approval beyond the password.
- **Showing the address:** the display can show the whole IP in sequence (e.g. "172." "20." "10." "5"), not just
  the last octet, which is only enough for someone who knows the rest.
- **Untested on an iPhone:** whether Safari on the hotspot iPhone can open its own clients' 172.20.10.x
  addresses, and whether `.local` names resolve there. These two decide whether the moving-station option works.

## Radio sharing (BLE against Wi-Fi)

- One 2.4 GHz radio, shared by time. IDF's coexistence module splits time into Wi-Fi and BLE slices while Wi-Fi
  is connected (BLE gets everything while Wi-Fi is idle), and each request carries a priority that can take the
  radio during the other side's slice. Not 50/50, not random.
- **Ranking (from Espressif's docs, not measured):** high: Wi-Fi beacon reception, ACKs, the connect handshake;
  BLE connection events (I believe the controller raises their priority after several in a row are missed, near
  the supervision timeout). Middle: BLE advertising. Lowest: BLE scanning, and Wi-Fi scanning (which holds a
  channel for its whole dwell).
- **For the mesh:** the Coded scanning suffers first (slower discovery and rejoining near a Wi-Fi button).
  Connection events survive, but Coded S8 events are long (a ~120-byte frame is several ms of air at 125 kb/s).
- IDF's coexistence table marks some SoftAP + BLE combinations as less stable: read it for the C6 before
  choosing SoftAP for anything long-lived.

**What an AP must do:** beacon every beacon interval (102.4 ms by default); after each DTIM beacon, send buffered
broadcast and multicast; answer probes, authentication and association; ACK every unicast frame within SIFS
(10 µs). There are no defined receive windows (stations send whenever they win CSMA/CA), so an AP listens all the
time and can't sleep (IDF's SoftAP has no power save for itself, I believe). Tens of mA continuously. While BLE
holds the radio the AP is deaf: clients retry and drop rate, and enough missed beacons and the phone decides the
AP is gone.

**A station doesn't listen all the time:** it sets the power-management bit and dozes; the AP buffers its unicast
frames and flags them in the TIM of each beacon. It wakes every DTIM (`WIFI_PS_MIN_MODEM`) or listen interval
(`WIFI_PS_MAX_MODEM`), collects anything flagged (ESP uses a null-data frame), and can transmit whenever it likes.
With `CONFIG_PM` it light-sleeps in between. Cost: frames to it wait up to a DTIM period (~100 ms at DTIM 1),
fine for this protocol; for coexistence it needs the radio for a few ms per beacon plus traffic. The DTIM an
iPhone hotspot uses is unknown.

## The options

### A. Pocket C6 gateway (best all-rounder)

Any C6 (a spare devkit, not necessarily a button) on a power bank in the admin's pocket. It joins the mesh over
BLE like a button and serves the page over Wi-Fi to the admin's phone (as a SoftAP, or as a station on the phone's
hotspot). It moves with the admin, so nothing needs to work out where the admin is; power doesn't matter on a
power bank; only the gateway pays the coexistence cost. Needs the mesh to accept a node with no game role.

### B. Android phone with internet as a relay, through a server (smoothest for iPhone users)

Any Android phone with mobile data near any button (a player's, or a spare phone left by a button) runs the HTTPS
page, connected to a button over BLE, and bridges frames to a server. Admins anywhere open the website, which
talks to the server. No Wi-Fi anywhere: two phones with internet, one of them with BLE, and the BLE backbone
between the buttons. Some extra latency (likely 100-300 ms).

- **The server:** GitHub Pages is static only, so it can't relay. Cloudflare (the domain is already there) can:
  a Worker plus a Durable Object holding a "room" with two WebSockets (the bridge and each admin), forwarding
  frames both ways. Durable Objects are on the free plan; WebSocket hibernation keeps idle rooms cheap. Check the
  free-plan limits (requests per day, Durable Object duration) before relying on it.
- **The protocol:** the same frames, wrapped. The page gets a third transport (BLE, local WebSocket, relay).
- **Auth:** a room id plus a shared secret, set by the bridge and given to admins (a link or a QR code). Anyone
  with it can command the network, so it shouldn't be guessable or reused.
- **The bridge phone:** Android Chrome throttles background tabs and may drop the work when the screen is off;
  use the Screen Wake Lock API and keep the page in the foreground. Untested how long a backgrounded tab keeps a
  GATT connection.
- **Variant:** the bridge could be the pocket C6 with a phone hotspot giving it internet, so no Android is needed
  (the C6 talks to the server itself, over TLS).

### C. Moving station on the admin's hotspot (best with no internet)

The user's design. Buttons are Wi-Fi stations; the admin turns on their phone's hotspot; one button at a time
joins it, the nearest, and hands over as the admin walks around.

- **Bootstrap:** credentials come from the GitHub page (someone with BLE), or from a short-lived SoftAP setup page
  on a button. The mesh spreads them to every button, as a write-only setting: the password must not appear in any
  published config or hot item, since anyone with the page can read those.
- **Shared identity:** every button uses the same locally administered MAC on its station interface, and only one
  is associated at a time (break before make: the old one disassociates, then the new one associates and does
  DHCP). The hotspot leases by MAC, so the IP stays the same; the mesh can also pass the lease so the new holder
  asks for that address directly. The page sees its WebSocket drop and reconnects to the same IP 1-3 s later.
  localStorage stays with one origin, a reload works after iOS discards a background tab, and the page never needs
  to know which button it's talking to. Two at once with the same MAC would break it (each association replaces
  the other).
- **Choosing who holds it** (the hard part: nobody knows in advance where the phone is, so it relies on the
  hotspot's beacons): the holder sees the hotspot's RSSI all the time; when it falls, the mesh asks the holder's
  BLE neighbours to scan once on the hotspot's channel (one dwell of ~110 ms catches a beacon), and the strongest
  takes over. Only neighbours scan, only when the signal falls.
- **Station power save** makes this cheap on the holder and light on the mesh.

### D. Every button its own SoftAP

The simplest to reach: a fixed address (`http://192.168.4.1` on every button), so a page kept open (or reloaded)
works on whichever button it's near, and localStorage sticks to one origin. Same SSID with different BSSIDs is
ordinary roaming: the phone moves between them by itself as a known network, no re-approval. But an AP can't sleep
and eats airtime against BLE (scanning most), so a button hosting one unused all night is a heavy cost. Workable if
it's off by default and turned on per button (the menu below), with an idle timeout.

- **One giant AP across buttons** (same SSID and the same BSSID, as single-channel "virtual cell" enterprise gear
  does): not practical. That gear has a controller deciding which AP ACKs each client, within SIFS; the ESP's
  Wi-Fi MAC is closed and the mesh is far too slow to coordinate it, so several buttons would beacon and ACK at
  once and collide.

### E. SoftAP to start, then station (the bootstrap flow)

A button's SoftAP for a while: the admin joins it, opens the page, gives it the hotspot's name and password; then
it (and the network) switches to option C. Also a fallback: turn the SoftAP back on from the menu. The page offers
"reverse to station".

## Turning it on without a page

Wi-Fi is either always on (too costly, except on a gateway) or needs a way in with no interface (or an Android user
turning it on for someone else). A **tap menu** in place of the 3- and 4-tap counts:

- **Entry:** a sequence across the two faces (e.g. left, right, left, right). Both teams mashing one button
  doesn't happen in play (one team wants it held, the other keeps enemies away), so an alternating sequence is
  safe from accidents.
- **Inside:** one face steps through battery, line, Wi-Fi, the IP; a hold selects; a timeout exits.
- **Wi-Fi item:** "VVi" on one display and "Fi" on the other (it may read as "uui", but gets the point across).
  Selecting it turns the SoftAP on; an option reverses to station mode.

## What it would touch

- **Firmware:** a Wi-Fi module started and stopped on demand (deinit frees the RAM): station with power save, SoftAP
  for setup, the shared MAC, reusing the lease. `esp_http_server` serving the gzipped page (embedded at build time,
  so the page and firmware versions match) and a WebSocket endpoint whose messages go to the same command handler
  as GATT writes, with notifications to both. Mesh items: who holds Wi-Fi, handover requests, scan results, the
  credentials (write-only). Coexistence and power-management settings in sdkconfig; Wi-Fi off in the off and
  auto-off states. The tap menu, the IP on the display. For B: nothing on the buttons.
- **Page:** a transport layer (BLE, local WebSocket, relay) chosen by scheme and setting; reconnecting to the fixed
  address and showing a handover; setup for credentials and the AP/station switch on the GitHub page; the served
  copy with a version check; the demo.
- **Server (B only):** a Cloudflare Worker and Durable Object.
- **Docs:** the protocol over WebSocket and over the relay.
