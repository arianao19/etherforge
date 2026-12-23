# Security

`semfsd` accepts bytes from the network and from local 9P clients, and with `--sync-key` it carries its own cryptography. A flaw can leak or corrupt the files it stores.

## Reporting

Use GitHub's private vulnerability reporting ("Report a vulnerability" under the Security tab). Do not open a public issue for a security problem. Expect a first answer within a week.

## What etherforge protects

- With `--sync-key`, every sync datagram and every TCP catch-up frame is encrypted with ChaCha20 and authenticated with HMAC-SHA256 (encrypt-then-MAC). Keys are derived per (sender, receiver) pair and per channel, so no two links or channels share a (key, nonce) pair.
- Forged, corrupt and replayed packets are dropped: an epoch stored in `WAL.epoch` rejects old sessions, and a 64-packet window rejects replays within one.
- The key file must be a regular file with mode `0600`; the daemon refuses it otherwise.
- The 9P socket is created with mode `0600`, so only its owner can connect.
- Every parser that reads peer or client bytes is length- and range-checked and fuzzed by `semfs/test_fuzz` under ASan/UBSan.

## What it does not protect

- Without `--sync-key`, sync is plaintext and unauthenticated, and its port listens on every interface. Use it only on a trusted network or inside a tunnel such as WireGuard.
- With `--nfs-port`, any local user can connect and read and write the whole tree: the port listens on `127.0.0.1` only, but NFS credentials are not checked.
- After a receiver restarts, packets of the peer's current epoch recorded earlier are accepted once more. Records already merged are dropped as duplicates.
- Anyone with the key file can write to every node, under any node's origin, and can retire any node (`--retire`). All key holders are trusted alike. Guard the key like an SSH private key.
- Deleting `WAL.epoch`, or restoring an older copy, while the key is in use can repeat nonces. Make a new key if that file is lost.
- Traffic timing and volume are visible on the network.
- The cryptography (`semfs/auth.c`) is implemented in this repository, checked against FIPS 180-4, RFC 4231 and RFC 8439 vectors but not audited by a third party. For sensitive data, run sync inside WireGuard as well.
