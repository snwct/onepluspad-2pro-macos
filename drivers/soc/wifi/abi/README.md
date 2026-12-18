<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# IO80211Family / IOSkywalkFamily ABI of One Kernel Collection

`26C5035r-mac17j.json` pins the exact arm64e C++ ABI that `Sm8750AirLink` (`drivers/soc/wifi/Sm8750AirLink/`) compiles against for one macOS kernel collection: the vtable slot counts, arm64e `IA + addr` PAC diversities, resolved target symbols, `OSMetaClass` instance sizes, pure-virtual signatures, linked symbols, and `APPLE80211_M_*` event codes for `IO80211Family`, `IOSkywalkFamily`, `IONetworkingFamily`, and `corecapture`.

It holds **numbers and symbol names only**, and only what `drivers/soc/wifi/tooling/awdl-abi.py` reads: for the six IO80211 classes Sm8750AirLink subclasses and the four bases the generated headers declare (`IOEthernetController`, `IOSkywalkInterface`, `IOSkywalkNetworkInterface`, `IOSkywalkEthernetInterface`), the bundle, vtable address point, instance size, slot list (`[address, PAC diversity, target symbol]`), base slot count and pure-virtual slots; and the pinned addresses of the linked symbols. `awdl-abi.py check-kc` re-derives every slot, diversity, target symbol and instance size of all ten classes from the pinned collection's chained fixups and metaclass constructors, so the manifest is that collection's data. The C++ declarations under `pure_slots` are the one part the collection does not carry (those slots point at `___cxa_pure_virtual`); `check-object` holds the compiled subclasses to their slot counts and diversities. Generated C++ ABI headers (`AppleController26C5035r.h`, `AppleAwdlProtocol26C5035r.h`, and `AppleInfraProtocol26C5035r.h`) are build outputs produced by `drivers/soc/wifi/tooling/awdl-abi.py header` and are never hand-edited out of sync with the manifest.

| Field | Value |
| --- | --- |
| Kernel collection | macOS **27.3** build **26C5035r**, `kernelcache.release.mac17j` |
| Collection SHA-256 | `d1003b5143ffd88439b4d45b6017f587171cfe6855660bed05370a2ea5db9fe9` |
| `IO80211Controller` | `com.apple.iokit.IO80211Family` `1200.13.1`, instance size `0x128` (296 B), **471** slots (base 400), **12** pure virtuals |
| `IO80211SkywalkInterface` | `com.apple.iokit.IO80211Family` `1200.13.1`, instance size `0x128` (296 B), **475** slots (base 364), 0 pure virtuals |
| `IO80211VirtualInterface` | `com.apple.iokit.IO80211Family` `1200.13.1`, instance size `0x130` (304 B), **521** slots (base 475), **1** pure virtual (slot 504 `setMacAddress`); `enable` = slot 272 (`0xa4ed`), `disable` = slot 273 (`0xf2f6`, inherited from `IO80211SkywalkInterface`), `configureIfnet` = slot 492 (`0x11b5`) |
| `IO80211AWDLProtocol` | `com.apple.iokit.IO80211Family` `1200.13.1`, instance size `0x130` (304 B), **585** slots (base 521), **65** pure virtuals (slot 504 + slots 521–584) |
| `IO80211InfraInterface` | `com.apple.iokit.IO80211Family` `1200.13.1`, instance size `0x130` (304 B), **484** slots (base 475), **1** pure virtual (slot 483 `setMacAddress(mloAddrArray &)`) |
| `IO80211InfraProtocol` | `com.apple.iokit.IO80211Family` `1200.13.1`, instance size `0x130` (304 B), **690** slots (base 484), **207** pure virtuals (slot 483 + slots 484–689) |
| Linked symbols | 68 uniquely exported symbols across `com.apple.kernel`, `IO80211Family`, `IOSkywalkFamily`, `corecapture` |

## Build-Time Gates (`drivers/soc/wifi/tooling/awdl-abi.py`)

- `awdl-abi.py header [--abi DATA.json] --out DIR`: generates `AppleController26C5035r.h`, `AppleAwdlProtocol26C5035r.h`, and `AppleInfraProtocol26C5035r.h` from the pinned manifest.
- `awdl-abi.py check-kc [--abi DATA.json] KC.bin`: refuses any kernel collection whose SHA-256, `OSMetaClass` instance sizes, or vtable slots (counts, symbols, `IA + addr` PAC diversities) of any of the ten classes differ from `26C5035r-mac17j.json`.
- `awdl-abi.py check-object [--abi DATA.json] --class Sm8750AirLinkController|Sm8750AirLinkInterface|Sm8750AirLinkInfra OBJECT.o`: parses Mach-O arm64e `ARM64_RELOC_AUTHENTICATED_POINTER` relocations and verifies exact slot count (471, 585, or 690), every 16-bit PAC diversity, zero `___cxa_pure_virtual` residue, exact allowlisted overrides (including `enable`/`disable` slots 272/273 and `configureIfnet` slot 492 on `Sm8750AirLinkInterface`), and exact Apple targets in every inherited slot (including slot 16 `__ZN15OSMetaClassBase8DispatchE5IORPC` after `llvm-objcopy --redefine-sym`).
- `awdl-abi.py check-imports [--abi DATA.json] [--descriptor KEXT.json] KC.bin OBJ1.o [OBJ2.o ...]`: verifies every undefined external symbol resolves uniquely in `KC.bin` (or `Sm8750WifiRadio.h` sibling exports from `Sm8750Wifi`).
- `awdl-abi.py self-test [--abi DATA.json]`: offline synthetic regression test verifying the gates accept valid 471/585/690-slot subclasses and refuse drifted PAC diversities, extra/missing slots, pure-virtual residue, stolen overrides, wrong keys/relocations, un-rebound slot 16, and changed KC SHA-256.

**Never carry slot numbers across macOS seeds.** Rebuild `26C5035r-mac17j.json` for a new donor collection; the gates are designed to fail loudly if the collection changes.
