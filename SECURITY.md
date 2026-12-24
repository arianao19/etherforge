# Security

`semfsd` accepts bytes from the network and from local 9P clients, and it carries its own cryptography. A flaw can leak or corrupt the files it stores.

## Reporting

Use GitHub's private vulnerability reporting ("Report a vulnerability" under the Security tab). Do not open a public issue for a security problem. Expect a first answer within a week.

## What etherforge protects

- Sync always needs a shared key. Every frame between nodes is encrypted with ChaCha20 and authenticated with HMAC-SHA256 (encrypt-then-MAC). Each connection has its own keys, made from the shared key and 32 random bytes of either side.
- A frame that is changed, repeated, left out, reordered or recorded from another connection closes the connection.
- The key file must be a regular file with mode `0600`; the daemon refuses it otherwise.
- The 9P socket is created with mode `0600`, so only its owner can connect.
- `--user NAME` gives up root before the daemon opens a file or reads a byte from anyone. On OpenBSD the daemon also limits itself with `pledge(2)` and `unveil(2)`.
- Every parser that reads peer or client bytes is length- and range-checked and fuzzed by `semfs/test_fuzz` under ASan/UBSan.

## What it does not protect

- The sync port listens on every interface. Anyone who can reach it can occupy the places for unproven connections (8, for 2 seconds each) and so delay a peer.
- A socket in a directory others can write, such as `/tmp`: another user can take the name before the daemon starts. Use a directory of your own.
- With `--nfs-port`, any local user can connect and read and write the whole tree: the port listens on `127.0.0.1` only, but NFS credentials are not checked.
- Anyone with the key file can write to every node, under any node's origin, and can retire any node (`--retire`). All key holders are trusted alike. Guard the key like an SSH private key.
- There is no forward secrecy: whoever gets the key can decrypt traffic recorded earlier. Make a new key on all nodes when a machine is lost.
- Outside OpenBSD there is no sandbox, only `--user`.
- Traffic timing and volume are visible on the network.
- The cryptography (`semfs/auth.c`) is implemented in this repository, checked against FIPS 180-4, RFC 4231 and RFC 8439 vectors but not audited by a third party. For sensitive data, run sync inside WireGuard as well.
