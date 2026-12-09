# Set up a Raspberry Pi Zero 2 W as the eufy S4 light bridge

You're helping the user on their Windows PC. A Raspberry Pi Zero 2 W is plugged into this PC by USB, and nobody knows what state it's in. The goal is to get it running **s4bridge**, a small Python program that controls the user's eufy Permanent Outdoor Lights S4 over Bluetooth and serves a web page on port 8734. At the end, the Pi sits near the light controller on Wi-Fi and the bridge starts at boot.

Work one step at a time. If you can run commands on this PC (through a terminal or desktop-control tool), show each command before running it. If you can't, give the user each command to paste and ask them for the output. Stop and wait for the user wherever it says **Ask first**.

## Background

- The bridge runs today in Docker on a Proxmox VM called `docker3`, using a USB Bluetooth dongle (UGREEN BT6.0). That dongle hears almost nothing. In a 90-second raw scan it caught 54 broadcasts from all nearby devices combined, and only 1 from the light. So the bridge rarely finds the light. The Pi's built-in Bluetooth should do far better, and that's the reason for this move.
- The light's Bluetooth name is `T8L04_E318`. It has 144 lights and firmware v3.0.7.9. Always use the name, not the address: the address is a random one that can change.
- The light accepts only one Bluetooth connection at a time. The bridge on docker3 has to be stopped before the Pi's bridge is tested (step 7). The user's phone already has Bluetooth off.
- The light ends every Bluetooth connection after about 46 seconds, whatever is sent; the bridge just reconnects. This is known, so don't spend time on it.
- BlueZ's default link supervision timeout (420 ms) is too short for this light. Step 5 raises it to 6 s, and it must happen **before the bridge first connects**: the kernel keeps the parameters from a device's first connection.
- The code is at https://github.com/feetball/Eufy-S4-Lights (public). Its README has run instructions.

## 1. Find out what state the Pi is in

The Zero 2 W has two micro-USB ports: **PWR IN** (power only) and **USB** (data). In PowerShell:

```powershell
Get-PnpDevice -PresentOnly | Where-Object InstanceId -match 'VID_0A5C|VID_0525|VID_1D6B&PID_0104' | Format-Table Status, Class, FriendlyName, InstanceId -AutoSize
```

- **`VID_0A5C&PID_2764` ("BCM2710 Boot")**: no bootable SD card. The Pi is waiting in USB boot mode.
- **`VID_0525` or `VID_1D6B&PID_0104`** (USB Ethernet/RNDIS gadget, or a COM port): the Pi is running Linux with USB gadget mode.
- **Nothing**: the cable is in PWR IN, it's a charge-only cable, or the Pi isn't booting. Any of these is fine, because from now on USB is only needed for power.

Ask the user:
- Is there a microSD card in the Pi?
- Does this PC have an SD card reader?
- Is anything on the card worth keeping?

Whatever state the Pi is in, reflash the card (step 2). Don't try to recover an unknown install.

## 2. Flash Raspberry Pi OS Lite (64-bit)

**Ask first:** this erases the SD card. Get the user's OK, and confirm the drive letter with them.

1. Install Raspberry Pi Imager from https://www.raspberrypi.com/software/. Alternatively, try `winget install --id RaspberryPiFoundation.RaspberryPiImager`.
2. Unplug the Pi, take out the microSD card and put it in the PC's reader.
3. In Imager, choose:
   - Device: **Raspberry Pi Zero 2 W**
   - OS: **Raspberry Pi OS (other) → Raspberry Pi OS Lite (64-bit)**
   - Storage: the SD card. Check the size and drive letter twice.
4. In Imager's OS customisation settings, set:
   - Hostname: `s4bridge`
   - Username and password: the user chooses. The commands below work with any username.
   - Wi-Fi: SSID, password, and country `US`. The Zero 2 W only supports **2.4 GHz** Wi-Fi.
   - Time zone: `America/Chicago` (schedules fire at local time).
   - SSH: enabled. A password is fine. If the user has an SSH key, use it: paste the contents of `~\.ssh\id_ed25519.pub`, and run `ssh-keygen -t ed25519` first if that file doesn't exist.
5. Write the card and let Imager verify it.

The user types passwords into Imager directly. Never put them in a file or repeat them in chat.

If there's no SD card reader, tell the user they need one (a cheap USB reader works) and stop there. Don't try USB-boot workarounds unless the user asks for them.

## 3. First boot and SSH

1. Put the card in the Pi and power it from either micro-USB port. The first boot takes 2–5 minutes: it resizes the card and reboots once.
2. In PowerShell, run `ping -4 s4bridge.local`. If the name doesn't resolve, find the Pi's IP address in the router's list of connected devices.
3. Run `ssh <user>@s4bridge.local` (Windows 10 and 11 include SSH) and accept the host key.

Every command from here on runs **on the Pi**, over SSH.

## 4. Update and check Bluetooth

```bash
sudo apt update && sudo apt full-upgrade -y
sudo apt install -y git python3-venv bluez
rfkill list bluetooth                     # want "Soft blocked: no"
sudo rfkill unblock bluetooth             # only if it was blocked
bluetoothctl show | grep -E 'Controller|Powered'   # want "Powered: yes"
groups | grep -qw bluetooth || sudo usermod -aG bluetooth "$USER"   # if this added the group, log out and back in
```

If `bluetoothctl show` says "No default controller available", run `sudo reboot` once and check again. If the controller is still missing after the reboot, stop and tell the user.

## 5. Raise the Bluetooth link timeout (before the first connection)

```bash
sudo sed -i 's/^#ConnectionSupervisionTimeout=.*$/ConnectionSupervisionTimeout=600/' /etc/bluetooth/main.conf
grep -n '^ConnectionSupervisionTimeout' /etc/bluetooth/main.conf   # must print the line
sudo systemctl restart bluetooth
sudo cat /sys/kernel/debug/bluetooth/hci0/supervision_timeout       # want 600
```

600 means 6 seconds (the unit is 10 ms). If `grep` prints nothing, the file has no matching commented line. In that case, add `ConnectionSupervisionTimeout=600` by hand under the `[LE]` section with `sudo nano /etc/bluetooth/main.conf`, then restart Bluetooth again. If the last command can't find the file, skip it; it's only a check.

## 6. Install the bridge

```bash
cd ~
git clone https://github.com/feetball/Eufy-S4-Lights.git
python3 -m venv ~/s4-venv
~/s4-venv/bin/pip install -r ~/Eufy-S4-Lights/requirements.txt
```

pip can take 5–10 minutes on the Zero. If the user says newer changes have been pushed to GitHub, run `git -C ~/Eufy-S4-Lights pull`.

## 7. Test it in the foreground

**Ask first:** the bridge on docker3 must be stopped, or the two will compete for the light's single connection. The user can ask Claude Code (running in VS Code, connected to docker3) to stop it. Wait until the user confirms it's stopped.

```bash
cd ~/Eufy-S4-Lights
~/s4-venv/bin/python -m s4bridge --name T8L04_E318
```

Within a minute or two the log should say `connected to T8L04_E318 (...)`. Open `http://s4bridge.local:8734` on the PC and turn the lights on and off, or paint a colour, to confirm they respond.

To check reception, run this in a second SSH session. It does a 60-second scan through the bridge:

```bash
curl -s -X POST -H 'Content-Type: application/json' -d '{"seconds":60}' http://127.0.0.1:8734/api/scan \
  | python3 -c 'import json,sys; [print(r["name"], "best signal", r["rssi_best"], "dBm,", r["adverts"], "adverts") for r in json.load(sys.stdin)["devices"] if r.get("light") or r.get("target")]'
```

Good reception means the light is heard many times a minute, with a signal better than -80 dBm. On docker3 it was heard about once a minute. Also watch the log: after each 46-second hang-up, the next `connected to` line should follow within seconds, not minutes.

When the test is done, stop the bridge with Ctrl+C.

## 8. Start it at boot

```bash
sudo tee /etc/systemd/system/s4bridge.service >/dev/null <<EOF
[Unit]
Description=eufy S4 lights bridge
After=bluetooth.target network-online.target
Wants=network-online.target

[Service]
User=$USER
WorkingDirectory=$HOME/Eufy-S4-Lights
ExecStart=$HOME/s4-venv/bin/python -m s4bridge --name T8L04_E318
Restart=on-failure
RestartSec=10

[Install]
WantedBy=multi-user.target
EOF
sudo systemctl daemon-reload
sudo systemctl enable --now s4bridge
systemctl status s4bridge --no-pager
journalctl -u s4bridge -f        # Ctrl+C to stop watching
```

Also check:
- `timedatectl` should show `America/Chicago`.
- The bridge keeps scenes, schedules and settings in `~/.s4bridge/data.json`. If the user wants the ones from docker3, Claude Code can copy `data/data.json` across; stop the service while that's done.

## 9. Move it into place

1. Run `sudo poweroff`.
2. Move the Pi to within a few metres of the light controller box. Indoors, on the other side of the wall from the box, is fine.
3. Power it from any USB charger.

After it boots, `http://s4bridge.local:8734` works from any phone or computer on the same Wi-Fi. If the scan in step 7 now shows a signal worse than -80 dBm, move the Pi closer.

## Done when

- `systemctl is-enabled s4bridge` and `systemctl is-active s4bridge` both say yes (`enabled`, `active`).
- The page at `http://s4bridge.local:8734` loads and changes the lights.
- The scan hears the light many times a minute.

## Report back

Give the user a short summary to pass back to Claude Code on docker3:

- the light's signal and advert count from the scan
- how long reconnects take, from `journalctl -u s4bridge`
- any errors

Claude Code will then shut down the docker3 bridge for good. It can also make the bridge reconnect immediately after the light's 46-second hang-up.

## Don't

- Don't flash a card without the user confirming the card and the drive letter.
- Don't run the Pi's bridge while docker3's is running.
- Don't expose port 8734 to the internet. The page has no password.
- Don't write the Wi-Fi or Pi passwords into any file.
