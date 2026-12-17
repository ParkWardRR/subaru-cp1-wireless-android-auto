# Google Automotive Link TLS Certificates

These PEM files were extracted from `libaauto-developers-auth.so` (12 KB) in the
CP1 firmware. They are the TLS certificates that Google's Android Auto protocol
uses to authenticate the head unit to the phone.

## What each file is

| File | Type | Subject | Issuer | Validity |
|------|------|---------|--------|----------|
| `root-cert.pem` | X.509 Certificate | `O=Google Automotive Link, L=Mountain View` | Self-signed | 2014-06-06 to 2044-06-05 |
| `client-cert.pem` | X.509 Certificate | `O=Google-Linux-Reference` | Google Automotive Link | 2014-08-12 to 2044-08-11 |
| `private-key.pem` | RSA Private Key | Matches `client-cert.pem` | — | — |

## How they're used

The Android Auto protocol uses TLS (transport layer security) to encrypt the
data stream between the phone and the head unit. During the TLS handshake:

1. The head unit presents `client-cert.pem` to prove it's a legitimate AA receiver
2. The phone verifies it against `root-cert.pem` (the Google root)
3. `private-key.pem` is used to complete the cryptographic handshake

This all happens inside `GalReceiver`'s `SslWrapper` class — **above** the
Transport layer. The Transport (whether USB or Wi-Fi) just carries the encrypted
bytes. This means a Wi-Fi Transport doesn't need to touch any certificate logic.

## How they're loaded

Two authenticator classes exist in the firmware:

| Class | Library | How it loads certs |
|-------|---------|-------------------|
| `DevelopersAuthenticator` | `libaauto-developers-auth.so` (12 KB) | **Embedded in the .so binary** (these files) |
| `FSAuthenticator` | `libaauto-fs-auth.so` (16 KB) | Reads from filesystem paths |

The production firmware uses `DevelopersAuthenticator` (embedded certs). Both
feed into the same `SslWrapper::init(rootCert, clientCert, privateKey)` call.

## Emulation confirmation

On zagato (x86_64 AlmaLinux 10), loading `libaauto-developers-auth.so` and
calling `SslWrapper::init` with these PEMs returned success:

```
SslWrapper::init(root=1284, client=1146, key=1703) SUCCESS (exit 0)
```

(The numbers are the PEM string lengths in bytes.)

## For research purposes only

These certificates are documented here to support the wireless Android Auto
research. They are Google's certificates embedded in Subaru's firmware for the
purpose of running Android Auto. They are not secret (they're in every CP1 unit
sold) but they are Google's property.
