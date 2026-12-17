# Firmware Format

How CP1 firmware updates are packaged, what's inside, and how they're signed.

All findings are from `Version13(RC2304)_F31BMM151-680(Mid).zip` (1.9 GB), unpacked
with [sparkcyf/subaru-denso-tools](https://github.com/sparkcyf/subaru-denso-tools).

---

## Update package structure

A firmware update is a ZIP file containing:

```
Version13(RC2304)_F31BMM151-680(Mid).zip
 |
 +-- HASHLIST.DAT          64 bytes, CRC32 checksums of the 3 KWI files only
 +-- LOADING_VCP.KWI       452 KB   Denso VCPU (main processor) loader
 +-- LOADING_ADP.KWI       201 KB   Yamaha audio DSP loader
 +-- LOADING_TUN.KWI       4.6 MB   Clarion radio tuner loader
 +-- ALLUPD-NAVI.pkg       5.2 GB   The main firmware package (everything else)
```

The three `.KWI` files are small firmware blobs for the coprocessors. The real payload
is `ALLUPD-NAVI.pkg`.

## ALLUPD-NAVI.pkg format

A proprietary big-endian container. Header layout:

```
Offset  Size    Field
0x00    4       header_size (big-endian u32) = 0x149c
0x04    4       constant = 4
0x08    32      platform name = "NAVI"
0x2C    varies  release string = "2000-01-01-01"
0x54    4       format tag = "TIFF"
0x58    4       group_count = 4
0x5C    4*N     group_offsets (absolute offsets to each group)
```

Each group has a name, model string, and a list of entries:

| Group | Entries | Contents |
|-------|---------|----------|
| `NAVIQRFS` | 2 | QNX root filesystem (`QNX_rfs.img`, 600 MB) + its `HASHLISTEX.DAT` |
| `NAVILRFS` | 2 | Linux root filesystem (`Linux_rfs.img`, 3.4 GB) + its `HASHLISTEX.DAT` |
| `NAVIHVOS` | 20 | Hypervisor: `bzImage` (Linux kernel), `hvImage_abl_emmc.img`, 6 VM configs (`linux.config_1..6`), their `.sign` signature files, mount scripts |
| `NAVIGRC` | 8 | TomTom navigation map data |

Each entry has: 128-byte name, type (always 2), 8-byte size, 8-byte offset into the
package file.

**Unpacker:**
```sh
python3 unpack_pkg.py ALLUPD-NAVI.pkg --extract ./unpacked
```

## Filesystem images

| Image | Filesystem | Size | Partitioning |
|-------|-----------|------|--------------|
| `QNX_rfs.img` | QNX6 | 600 MB | Dual-root A/B on `/dev/hda6` and `/dev/hda7` |
| `Linux_rfs.img` | ext4 | 3.4 GB | Dual-root A/B on `/dev/vda` and `/dev/vdb` |
| `hvImage_abl_emmc.img` | ext2 | 32 MB | Hypervisor binary (20 MB) |

The dual-root (A/B) scheme means two copies of each filesystem exist on the eMMC.
Updates write to the inactive slot; on success, the bootloader switches to it. This
provides rollback if an update fails.

Mount the Linux image for analysis:
```sh
sudo mount -o loop,ro Linux_rfs.img /mnt/cp1
```

## Integrity and signing

The firmware has three layers of integrity checking, in order from weakest to strongest:

### Layer 1: Outer HASHLIST.DAT (CRC32, not security)

Covers only the three `.KWI` files. Does **not** cover `ALLUPD-NAVI.pkg`.

```
Format (big-endian):
  header: u16 header_size=16, u16 count=3, u16 record_size=16, u16 flags=0x0c00
  records: truncated name + CRC32 (big-endian u32)
```

CRC32 detects accidental corruption. It is not a security control — anyone can
recompute a CRC32.

### Layer 2: HASHLISTEX.DAT (CRC32, not security)

Inside the package, each group has its own `HASHLISTEX.DAT`:

```
Format (big-endian):
  header: u16 header_size=16, u16 count, u16 record_size=160, u16 flags=0x8000
  records: name[128] + CRC32 (big-endian u32)
```

CRC32 is computed over the **entire file** (e.g., all 3.4 GB of `Linux_rfs.img`).
Again, not a security control.

### Layer 3: RSA signatures (.sign files)

Some files have accompanying `.sign` files containing 256-byte RSA-2048 signatures:

| File | Has .sign? |
|------|-----------|
| `bzImage` (Linux kernel) | Yes |
| `linux.config_1` through `linux.config_6` | Yes |
| `Linux_rfs.img` (the entire Linux filesystem) | **No** |
| `QNX_rfs.img` (the QNX filesystem) | **No** |
| `hvImage_abl_emmc.img` (hypervisor) | **No** |
| Navigation map data | **No** |

The kernel and VM configs are individually signed. The filesystem images are not.

### Layer 4: soft_vup package verification (RSA)

The USB update installer (`soft_vup`) performs RSA verification of the update package
as a whole. Evidence from strings in the binary:

```
(param_soft_vup->crypt.sig_type == D_MVUP_CRYPT_AES_RSA)
Rpdac_request_sign_verify
Rpdac_request_verify
/usr/etc/repro-public-key.pem
/data/swupdate/session_info/key.dat
```

Source paths leaked in the binary:
```
/home/ivilinux/jkfs/jks_slave/workspace/GB8_SL_gb8midnam_linux_repro_XM_build/linux/RPDAC/src/rpdac_verify.c
/home/ivilinux/jkfs/jks_slave/workspace/GB8_SL_gb8midnam_linux_repro_XM_build/linux/MVUP/src/mvup_verchk.c
```

## The public key problem

The verification key is at `/usr/etc/repro-public-key.pem`. Despite the `.pem`
extension, it is **not standard PEM or DER format**. It's a 515-byte proprietary
binary:

```
Offset  Hex                 Meaning
0x00    ad 17 5d cf         Magic number (0xcf5d17ad little-endian)
0x04    00 00 00 00         Unknown
0x08    00 00 00 08         Unknown (8)
0x28    00 00 01 c3         Unknown (451)
0x2C    00 00 00 10         Unknown (16)
0x30    5e d8 5a 27 ...     Key material (467 bytes to end of file)
```

OpenSSL interprets it as `EncryptedPrivateKeyInfo` but can't parse it further
(`asn1parse` fails: "header too long"). It may be a custom ADIT/Denso key container.

**What this means for modifying firmware:** You can edit the filesystem images
(they only have CRC32), recompute the CRC32 in HASHLISTEX, and re-pack the
package. But `soft_vup` will reject it because the RSA signature doesn't match.
Without the private key or a verification bypass, modified firmware cannot be
installed via the normal USB update path.

## Hypervisor VM configuration

The QNX hypervisor runs the Linux guest with this configuration (from `linux.config_*`):

```
CPU:        3 cores (runmask 2,3)
Network:    virtio-net, MAC a0:b0:c0:d0:e0:f1, static IP 172.16.21.3/24
GPU:        Intel i915 GVT passthrough (multiple display outputs)
Root:       /dev/vda or /dev/vdb (alternating = A/B slots)
Kernel:     /mnt/vm/linux/bzImage
Options:    crashkernel=96M, page_poison=1
```

## Version strings

```
Platform:   F31BMP151-680
SoC:        F31BMM151-680
Linux:      F31BML151-604
Hostname:   gr-mrb-64
OS:         mel-automotive-adit (ADIT embedded Linux Platform - Genivi6)
Kernel:     4.9.52-i915-gvt_qnx-g1a7e35a
```

## Tools

- [sparkcyf/subaru-denso-tools](https://github.com/sparkcyf/subaru-denso-tools) —
  ALLUPD unpacker, QNX host builder, serial console helper, HASHLISTEX verifier
- [gen6firmware.com](https://www.gen6firmware.com/) — firmware archive with download links
- [sgayou/subaru-starlink-research](https://github.com/sgayou/subaru-starlink-research) —
  Gen 3 (Harman) research. Different platform, but useful methodology reference.
