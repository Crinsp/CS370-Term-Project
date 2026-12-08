# CS370-Term-Project — Koba Cage

A Raspberry Pi 4 terrarium monitor for Koba, a crested gecko. It uses a DHT11 temperature/humidity sensor and a TSL2591 light sensor.

**Team:** Zoe Ebert, Gerritt Ewing

## The problem

Koba's owner, Rose, mists the cage by hand twice a day. Each misting should bring humidity up to 80–90%, and between mistings it should sit around 55%. Cheap automatic misters run on a timer, not on measured humidity. Misting by hand means Rose can't tell whether the cage is actually in range. This matters more in a dry climate like Colorado. Commercial monitoring setups (sensors plus an app) are expensive.

## What the device does

- **Senses** temperature, humidity, and light inside the cage, 24/7.
- **Logs and analyzes** the readings and compares humidity and temperature against Koba's target conditions.
- **Shows** current conditions and alerts on a dashboard served only on the local network.
- **Advisory only:** it never controls a mister, heater, or light. Rose stays in control and the device tells her when to act.
- **Works offline:** no cloud services and no outbound network calls. It keeps working with the network cable unplugged.
- **Honest about failures:** if a sensor is dead, stale, or giving implausible readings, the dashboard says so instead of showing an old value as current.

## Design document (M2)

- Working draft: [`docs/DESIGN.md`](docs/DESIGN.md)
- Readable pages: [`docs/design/`](docs/design/README.md), also on the [wiki](https://github.com/Crinsp/CS370-Term-Project/wiki)
- PDF snapshot: [`docs/M2_DesignDoc.pdf`](docs/M2_DesignDoc.pdf)

## Safety

The biggest risk is harming Koba if the system is wrong. The device is advisory and all development happens away from the cage. It goes into Koba's cage only after it has been tested.

## How we work (the short version)

```
your PC                    GitHub                         the Pi
───────                    ──────                         ──────
code on a branch  ──push──▶ Pull Request
(fake sensors)              │  tests run automatically
                            │  partner reviews + approves
                            ▼
                           main  (merging does NOT deploy)
                            │
                            │  when we're happy with main:
                            ▼
                           Release v0.x.0  ───────────▶  runner deploys it
                                                          to /srv/cs370
```

- **Everyday coding happens on your own PC.** You don't need the Pi, because the code fakes the sensor readings when it's not running on one.
- **The Pi is only for testing with the real sensors.** Each of us has our own copy of the repo there, so we don't overwrite each other's work.
- **Nothing reaches the "live" Pi until we publish a release.** Merging into `main` is safe, and we decide together when to cut a release.

## Workflow (step by step)

1. Branch off `main`: `git switch -c my-feature`
2. Develop on your own PC. The code automatically uses **fake sensors** when it isn't on a Pi.
3. Need the real sensors? Test your branch in your own checkout on the Pi (see below).
4. Push and open a pull request. The **Tests** workflow runs on it. Get a teammate's approval, then merge into `main`.
   - The **Claude Review** workflow also reviews the PR and comments. If it goes red there are blocking issues: fix them, push, and it re-runs.
   - Nothing stops a direct push to `main` (branch protection needs GitHub Pro on a private repo), so stick to PRs.
5. Merging does **not** deploy. When `main` is at a good point, **publish a release** and that version deploys to the Pi:
   ```
   gh release create v0.1.0 --target main --generate-notes
   ```
   Or use the GitHub web UI: Releases → Draft a new release → choose a new tag like `v0.1.0`.
   - Pre-releases don't deploy.
   - To roll back: Actions → **Deploy to Pi** → Run workflow → pick an older **tag** under "Use workflow from". A branch is skipped: only tags deploy. Only roll back to `v0.1.0` or later. Every release from then on builds `build/` in the workflow. An older tree would have its `build/` deleted by the rsync and leave the services pointing at programs that no longer exist.

Deploys run on the Pi's self-hosted runner (`.github/workflows/deploy.yml`). The workflow builds the C core with `make` (a build failure stops the deploy before the Pi is touched), syncs the release into `/srv/cs370`, and runs `deploy.sh`. That script installs, enables, restarts and health-checks every service (see "Services" below), so the device is in use as soon as the run goes green. `/srv/cs370/VERSION` names the last release that passed its health check. If `/srv/cs370/VERSION.failed` exists, a newer release is on disk and failed its health check. Watch it in the **Actions** tab. If a service fails its health check the run goes red and shows that service's log.

## Developing on your PC

```
git clone https://github.com/Crinsp/CS370-Term-Project.git
cd CS370-Term-Project
python3 -m venv .venv
.venv/bin/pip install -r requirements.txt        # Windows: .venv\Scripts\pip ...
.venv/bin/python -m sensors                      # prints fake readings
.venv/bin/python -m unittest discover -s tests   # run tests
```

Requires Python 3.10+ (the Pi runs 3.13).

The C core builds with `make` (output in `build/`); `make test` runs its tests and `make asan` reruns them under AddressSanitizer. Both also run in CI.

In code, always get sensors through `get_sensors()`, so the same code works on both PCs and the Pi:

```python
from sensors import get_sensors

with get_sensors() as s:
    r = s.read()   # r.temperature_f, r.humidity, r.lux (temp/humidity may be None on a missed read)
```

Set `CS370_FAKE_SENSORS=1` to force fake sensors (even on the Pi), or `0` to force real ones.

## Testing on the Pi

Connect over SSH/Tailscale (or Claude Code remote control), then use **your own checkout**:

```
mkdir -p ~/dev/<your-name> && cd ~/dev/<your-name>
git clone https://github.com/Crinsp/CS370-Term-Project.git && cd CS370-Term-Project
git switch <your-branch>
scripts/setup-venv.sh          # on the Pi this also installs the hardware libraries
.venv/bin/python -m sensors    # real readings, Ctrl+C to stop
```

Rules:
- **Never edit `/srv/cs370`.** That's the deployed release, and the next deploy overwrites it.
- **Only one program can use the DHT11 at a time.** Tell your teammates before running anything on the real sensors.
- The DHT11 is read through the kernel `dht11` driver (`dtoverlay=dht11,gpiopin=4`, added by `scripts/setup-pi.sh`; reboot once). The overlay owns GPIO4, so `adafruit_dht` / libgpiod pulse readers will not work on it.

## Hardware

| Sensor | Connection |
|---|---|
| TSL2591 light | I2C bus 1: SDA pin 3, SCL pin 5, address `0x29` |
| DHT11 temp/humidity (3-wire board) | data → GPIO4 (pin 7), + → **3.3V** (pin 1), − → GND |

Check the I2C sensor with `i2cdetect -y 1` and the DHT11 with `cat /sys/bus/iio/devices/iio:device*/name` (expect `dht11`). The DHT11 reports whole °C and whole %RH.

## Rebuilding the Pi from scratch

If the SD card dies, nothing on the Pi needs saving except your own `~/.claude/projects` transcripts. Everything else is rebuilt from this repo:

1. Flash **Raspberry Pi OS (64-bit, trixie)** with Raspberry Pi Imager. In its settings, set hostname `piewing`, user `gerritt`, Wi-Fi, and **enable SSH**.
2. Boot it, log in, and run:
   ```
   sudo apt-get install -y gh && gh auth login
   gh repo clone Crinsp/CS370-Term-Project && CS370-Term-Project/scripts/setup-pi.sh
   ```
   `setup-pi.sh` installs the packages, enables I2C, creates `/srv/cs370`, enables lingering, joins Tailscale (it prints a login link), and re-registers the `pi` Actions runner in place of the old one. It then logs `gh` out again, because a repo-admin token must not sit on the Pi where the dashboard and daemons can read it (#84). Push and run `gh` from your PC. To push from your `~/dev/<name>` checkout on the Pi, use your own credentials, and remove them when you're done.
3. Reboot, then redeploy: Actions → **Deploy to Pi** → Run workflow → pick the latest release tag. Or publish a new release.

The new install has new SSH host keys, so on your PC run `ssh-keygen -R piewing` (and the same for its IP) before reconnecting. If Tailscale still has the old machine, the new one joins as `piewing-1`: remove the old one in the Tailscale admin console and rename the new one to `piewing`.

## Services

Every published release installs, enables, restarts and health-checks each unit in `systemd/` that has the line `# cs370-deploy: user` (`scripts/install-units.sh`). Today that covers the hub, store, rollup, analysis, both sensord units and the dashboard. They are systemd **user** units for `gerritt`, and lingering keeps them running after a reboot with nobody logged in. Check them with `systemctl --user list-units 'cs370*'`. `cs370-durability.service` has no marker and is never deployed, because it force-reboots the Pi.

**Adding a service** (for example the supervisor once it's real): add `systemd/cs370-<name>.service` with the marker line, `@CS370_REPO@` for the release directory and `@CS370_VENV@` for the Python venv, and `Restart=on-failure`. If it's a C program, add it to `BINS` in the Makefile. The next release builds, installs and health-checks it. Removing the file uninstalls the unit on the next release.

**Testing hardware from your own checkout** while the release is running: `systemctl --user stop cs370-sensord-dht` (or whichever unit holds the sensor), test, then `systemctl --user start` it again. Don't install same-named units from your clone, because the next release overwrites them. **A published release restarts every service, including one you stopped**, so check that nobody is about to publish one, or expect the deployed sensord to start reading the sensor again mid-test.

### The 48-hour soak

`scripts/soak.sh` records a soak run on the Pi (spec section 3.4). Run it from the deployed release so nothing in a personal checkout is involved:

```sh
/srv/cs370/scripts/soak.sh start                       # checks, START marker, live capture
/srv/cs370/scripts/soak.sh status                      # hours elapsed, latest heartbeat per daemon
/srv/cs370/scripts/soak.sh fault-kill cs370-sensord-dht  # kill -9, with a FAULT marker
/srv/cs370/scripts/soak.sh fault-note "unplugged light sensor"   # physical faults: note,
/srv/cs370/scripts/soak.sh fault-note "replugged light sensor"   # unplug 10 min, note again
/srv/cs370/scripts/soak.sh stop                        # after 48 h: export, summary, checksums
```

Everything lands in **`~/cs370-soak/latest/`** on the Pi as plain text: `daemons.log` (every service's lines, live), `kernel.log`, `snapshots.log` (hourly unit states, restart counts and measured VmRSS), `faults.log`, and at stop `journal-full.log` (the whole window re-exported from the persistent journal), `summary.txt` and `SHA256SUMS`. From the Mac, `scripts/soak_fetch.sh` copies the finished run into `docs/evidence/soak-<run>/` and verifies the checksums. **Nobody publishes a release during a soak**: a deploy restarts every service.

### Dashboard password

The first deploy generates a random password in `~/.config/cs370/dashboard.env` on the Pi (mode 0600). It is never printed to the Actions log and never overwritten. To see it: `grep PASSWORD ~/.config/cs370/dashboard.env`. To change it, log in and open **Password** in the dashboard menu, so no SSH is needed. Or edit that file, then `systemctl --user restart cs370-dashboard`. A new password must be at least 12 characters. Changing the password logs everyone out, because the session key is derived from it. A login lasts at most 12 hours.

The dashboard is at **`https://<pi-address>:8080`** (#96). The first deploy makes a self-signed certificate in `~/.config/cs370/tls/` (no network needed), so each browser shows a warning the first time. Accept it once for that device. Plain `http://` no longer works on that port. It answers to the Pi's IP addresses, its hostname, `<hostname>.local` and its Tailscale `*.ts.net` name. Any other `Host` gets a 400, which blocks DNS rebinding (#93). To reach it under another name, add `CS370_DASHBOARD_HOSTS=name1,name2` to `dashboard.env` and restart the unit.

## Securing the Pi

Most of this is OS configuration, not repo code, so it isn't applied by a release. Do it once after `setup-pi.sh`, and again after rebuilding the Pi. The threat model is LAN + Tailscale only: the Pi is never exposed to the internet, and GitHub (the deploy path) is the main remote way in.

- [ ] **SSH: keys only.** First check that your key logs you in (`ssh -o PasswordAuthentication=no gerritt@piewing`). Then:
  ```sh
  echo 'PasswordAuthentication no' | sudo tee /etc/ssh/sshd_config.d/10-keys-only.conf
  sudo systemctl reload ssh
  ```
- [ ] **Persistent logs.** Raspberry Pi OS keeps the journal in RAM only (`/usr/lib/systemd/journald.conf.d/40-rpi-volatile-storage.conf`, about 18 MB, gone at reboot). That is why an earlier soak kept nothing. `setup-pi.sh` fixes it; on a Pi set up before that, run:
  ```sh
  sudo mkdir -p /etc/systemd/journald.conf.d
  printf '[Journal]\nStorage=persistent\nSystemMaxUse=1G\n' | sudo tee /etc/systemd/journald.conf.d/50-cs370-persistent.conf
  sudo systemctl restart systemd-journald && sudo journalctl --flush
  ```
  Check: `ls /var/log/journal/*/` lists `system.journal` and `user-1000.journal`. `scripts/soak.sh start` refuses to run until it does.
- [ ] **sudo asks for a password.** Pi OS gives the first user passwordless sudo. Make sure you know the account's password (`passwd`), then `sudo rm /etc/sudoers.d/010_pi-nopasswd`.
- [ ] **Firewall.** The dashboard (8080) is reachable from the home LAN and Tailscale only, and SSH (22) from Tailscale only. Replace `192.168.1.0/24` with your LAN subnet (`ip -4 addr show wlan0`). Apply it **from a Tailscale SSH session**, or a LAN session gets cut off.
  ```sh
  sudo apt-get install -y nftables
  sudo tee /etc/nftables.conf >/dev/null <<'NFT'
  #!/usr/sbin/nft -f
  flush ruleset
  table inet filter {
    chain input {
      type filter hook input priority 0; policy drop;
      iif lo accept
      ct state established,related accept
      ip protocol icmp accept
      ip6 nexthdr ipv6-icmp accept
      udp dport 41641 accept                              # Tailscale direct connections
      ip saddr 192.168.1.0/24 udp dport 5353 accept       # mDNS, for piewing.local
      ip saddr 192.168.1.0/24 tcp dport 8080 accept       # dashboard on the LAN
      iifname "tailscale0" tcp dport { 22, 8080 } accept  # SSH and dashboard over Tailscale
    }
  }
  NFT
  sudo systemctl enable --now nftables
  ```
- [ ] **Security updates install themselves:** `sudo apt-get install -y unattended-upgrades` (on by default once installed; check `/etc/apt/apt.conf.d/20auto-upgrades`).
- [ ] **Tailscale ACLs.** In the admin console, allow only the end user's and the team's devices to reach the Pi, for example:
  ```json
  {"acls": [{"action": "accept", "src": ["group:koba"], "dst": ["tag:piewing:22,8080"]}]}
  ```
- [ ] **Router:** no port forwarding to the Pi, and UPnP off.
- [ ] **GitHub (repo admin, issue #83).** Only release tags deploy (`deploy.yml`). Also set:
  - Settings → Rules: a tag ruleset so only admins can create or move `v*` tags.
  - Branch protection on `main`: PR plus 1 approving review.
  - Settings → Environments → `pi`: a required reviewer (the deploy job runs in that environment).
  - Settings → Actions → General: "Require approval for all outside collaborators".
- [ ] **Known limitation: Python dependencies aren't hash-pinned.** `setup-venv.sh` installs from PyPI by version range, so a compromised release could reach the Pi on a deploy. Pinning with `pip install --require-hashes` needs a lock file covering the Pi's arm64 wheels (blinka and its dependencies). It is deferred past the M4 soak, not done.
