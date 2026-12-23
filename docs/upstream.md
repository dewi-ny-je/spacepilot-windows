# Upstream sync

This port follows [consi/axial](https://github.com/consi/axial) (`main`). A
weekly check reviews new upstream commits and ports the ones that apply to
Windows; macOS-only changes (Swift app, Xcode, Homebrew, signing) are skipped.

Last reviewed upstream commit: `0216bdab8721b5cdd2c61dc4297e2ddeffeeda2b`

| Reviewed | Upstream range | Ported |
| --- | --- | --- |
| 2026-10-29 | up to `0464842` (v0.2.4, 2026-09-25) | Already in the initial port |
| 2026-11-02 | `18fb3ae`..`b6b391a` (v0.2.5) | Web API fixes for clients that ignore `self:update` and send undeclared row-major matrices (`18fb3ae`, `1d86f6c`, `08a1279`, `8ab6b0b`); hardware calibrate (`b6b391a`) was already ported, only its extra invalid-device test cases added |
| 2026-12-14 | `7667e58`..`9061a19` (v0.2.5 final) | Per-profile axis remapping (`7667e58`, `464b1e1`); 2D outputs (`14453f1`, `015cab2`, `6e0301f`) as Windows `SendInput`: wheel, high-resolution wheel for pan, Ctrl+wheel for pinch, layout-aware Ctrl+plus/minus, arrow keys; SpaceMouse Wireless BT `256f:c63a` (`7975a31`); battery reports not counted as rejected (`3a85554`); transport-neutral labels (`b0c9036`); OpenSSL 3.5.10 (`4ca1bc2`, `753006d`); version 0.2.5 (`28f2cbe`). Skipped: Chrome trust (`a439c63`, macOS keychain only; Chrome on Windows reads the Windows store), release notes and macOS CI (`0c7c7b8`, `9061a19`), merge commits |
| 2026-12-21 | `ac6e249`..`0216bda` (v0.2.6) | Fixes for consi/axial#19 (`ac6e249`): `yields2D` ownership rule with its unit test; an idle device no longer takes over 2D output and a moving one starts from a clean state. Already in the port from earlier work: unawaited web transaction end (and the unanswered-`transaction` test pass), monitor/replay peers not pausing 2D, 30 lines/s and 1500 px/s rates. Version 0.2.6 (`0216bda`); its macOS release notes skipped |
