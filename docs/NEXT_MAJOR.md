# Next major

Breaking changes this repo means to make at its next major version, and why each waits. A minor keeps every
consumer's build; these would not. Each entry: what changes, what it replaces, since when it waits.

| Change | Replaces | Waiting since |
|--------|----------|---------------|
| `MshIdentity::ml_dsa_secret_key` goes: an identity signs through `sign` (`MshIdentity::FromSecretKey` for a host that holds the key bytes) | a private key copied into every link and handshake as plain bytes; pp-cpp-crypto's docs/SECRETS.md, step 3 | v9.16.0 (deprecated by doc comment) |
