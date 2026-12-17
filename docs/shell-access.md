# Shell Access

How to get a command line on the CP1 head unit's Linux guest.

The head unit runs Linux as a guest under a QNX hypervisor. All the interesting
software (Android Auto, CarPlay, Bluetooth, Wi-Fi) runs on the Linux side. These
are the confirmed ways to get a shell there.

---

## Vector 1: SSH (network, non-root)

The head unit runs an OpenSSH server on a non-standard port. The `adit-service`
account has an empty password.

### Evidence from firmware

**`sshd.socket`** (systemd socket activation):
```ini
[Socket]
ListenStream=0.0.0.0:5657
```

**`sshd_config`** (server configuration):
```
Port 5657
PermitRootLogin no
PermitEmptyPasswords yes
PasswordAuthentication yes
```

**`/etc/shadow`** (password database):
```
root:$6$H6n3F/m6l5X$7VzAD8...  (SHA-512, randomized — not crackable)
adit-service:::0:99999:7:::      (empty password field)
```

**`/etc/passwd`** (user definition):
```
adit-service:x:6498:6498:ADIT-Service:/home/adit-service:/bin/bash
```

### How to connect

```sh
ssh -p 5657 adit-service@<head-unit-ip>
# when prompted for password: press Enter (empty)
```

Or use the automated script in `tools/try_ssh_adit.sh`.

### What you get

A bash shell as `adit-service`. This user is not root. Groups:

| Group | What it gives you |
|-------|-------------------|
| `systemd-journal` | Read system logs (`journalctl`) |
| `dlt` | Read DLT (Diagnostic Log and Trace) logs |
| `shell` | General shell access |
| `media` | Access media files |
| `mnt-suid` | Mount with setuid (potential escalation) |

### Getting root from adit-service

`adit-service` is not in `sudo` or `wheel`. Escalation options to investigate:

1. **`sudo -l`** — check if any commands are whitelisted
2. **Writable systemd units** — `find /etc/systemd /run/systemd -writable 2>/dev/null`
   If you can write a unit that runs as root, create one that starts a root shell
3. **Setuid binaries** — `find / -perm -4000 2>/dev/null`
4. **PATH hijack** — if any root cron job or timer calls a command by name (not full
   path), place your own binary earlier in PATH
5. **Kernel exploits** — kernel 4.9.52 has known local privilege escalation CVEs,
   though the QNX hypervisor may limit some of them

### Finding the head unit's IP address

The Linux guest is configured with static IP `172.16.21.3/24` on a virtio network
interface (from the hypervisor VM config). Whether you can reach this from outside
depends on how the head unit's network is bridged to the vehicle bus.

If you're on the same network segment as the head unit:
```sh
nmap -p 5657 172.16.21.0/24
# or if you know the IP:
nc -zv 172.16.21.3 5657
```

---

## Vector 2: Serial console (physical, instant root)

If you can open the head unit case, there is a UART debug port that gives root
access immediately with no password.

### Evidence from firmware

**`serial-getty-ttySC0.service`**:
```ini
[Service]
ExecStart=/sbin/agetty --autologin root -L 115200 ttySC0 vt100
```

The key flags:
- `--autologin root` — logs in as root automatically, no password prompt
- `115200` — baud rate
- `ttySC0` — SC16IS752 dual UART chip (common in automotive head units)

### What you need

| Item | Purpose | Cost |
|------|---------|------|
| USB-to-serial adapter (3.3V TTL) | Connect to the UART pins | $5–15 |
| Dupont wires (female-to-female) | Connect adapter to board header | $2 |

Use an adapter based on CP2102 or FT232R. **Must be 3.3V TTL** — a 5V adapter
will damage the head unit.

### How to connect

1. Open the head unit case
2. Find the SC16IS752 UART chip on the board — look for an unpopulated header nearby
3. Identify TX, RX, and GND pins (use a multimeter or logic analyzer)
4. Connect: adapter TX → board RX, adapter RX → board TX, adapter GND → board GND
5. Open a terminal:
   ```sh
   picocom -b 115200 /dev/ttyUSB0
   # or
   screen /dev/ttyUSB0 115200
   ```
6. You should see a root shell prompt immediately

### What you get

A root shell with full access to the Linux guest. No restrictions, no password.

---

## Vector 3: Firmware modification (blocked)

You could modify the filesystem image to change the root password or add an SSH
key, then re-flash via USB update. But this is currently blocked.

### Why it's blocked

The USB update installer (`soft_vup`) performs RSA-2048 signature verification:

```
(param_soft_vup->crypt.sig_type == D_MVUP_CRYPT_AES_RSA)
Rpdac_request_sign_verify
/usr/etc/repro-public-key.pem
```

The public key is in a proprietary binary format (515 bytes, magic `0xcf5d17ad`) —
not standard PEM. Without the matching private key, you can't sign a modified
firmware package.

### What about CRC32-only files?

The filesystem images (`Linux_rfs.img`, `QNX_rfs.img`) have only CRC32 checksums
in `HASHLISTEX.DAT` — not cryptographic signatures. But `soft_vup` appears to verify
the entire update package with RSA before extracting any files, so modifying just the
CRC32 isn't enough.

### Possible research directions

- Reverse `soft_vup`'s signature verification logic (source paths leaked:
  `rpdac_verify.c`, `mvup_verchk.c`)
- Look for verification bypass bugs (what happens if `.sign` is missing? fail-open?)
- Look for factory/repro mode with weaker checks (`## Factory Auto Repro Start`
  strings exist in `soft_vup`)
- Compare with CVE-2018-18203 (Harman Gen 3 had a signature-check bug in USB updates)

---

## Which vector to use

| Situation | Use |
|-----------|-----|
| Bench unit, case open | **Serial** — fastest, root immediately |
| Bench unit, case closed, on network | **SSH** — no disassembly needed, but non-root |
| In-car unit (never experiment on your daily driver) | **SSH** if reachable — but get a bench unit first |

---

## First things to run after getting a shell

```sh
# System info
uname -a
cat /etc/os-release

# Running services
systemctl list-units --type=service --state=running

# Android Auto process
ps aux | grep androidauto

# Wi-Fi capabilities (the key remaining question)
iw list | grep -A 20 "valid interface combinations"

# Network layout
ip addr
ip route

# What's listening
ss -tlnp
```
