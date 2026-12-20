# NOTICE — NVIDIA Streamline SDK headers

This directory contains the MIT-licensed headers required by the optional
NVIDIA DLSS-G / Streamline integration, together with the upstream Streamline
license text, stored verbatim. They are **not** covered by this project's
license.

| File | Bytes | SHA-256 |
|---|---|---|
| `LICENSE.txt` | 1591 | `7b6f23e7d6f3ad6292f9308d2b42cdc3d82ae4e9b2abb55f230279d83bedd43d` |
| `sl.h` | 2201 | `e1e81a7428d15b30db37587e9469bd68a56d630d820a4accec0aee3b17e157dd` |
| `sl_appidentity.h` | 206 | `1337385ac9867d66fa6beb34c750e79aaf25a74a156a47e83f24937299dade87` |
| `sl_consts.h` | 12814 | `17de74afda2cb96204ff380464bed926f660d92015fe0304dff4e329509c88b9` |
| `sl_core_api.h` | 17127 | `328dc3a2c1dee579c200ca97e2d5b1ec38c893be4ba2745ef5ad506af7172e81` |
| `sl_core_types.h` | 34283 | `f420cb052ce14489fc9fa0d933c3ed81a010deb01fa13b1aa8d45da1c5ba3234` |
| `sl_device_wrappers.h` | 205 | `af7741305b1a468c3a83efaa2005ecd53d2ffd7aadb8ec6868c9dcb4a8a8e3a1` |
| `sl_dlss_g.h` | 10941 | `1fc18cbe004e280df1f787276d08a1b28b8a8c4c65856fbaa659f56dff6a915d` |
| `sl_pcl.h` | 5726 | `f43c5135fc8d5349ccd345e424f8cf1f61953a9f17e9897204b0741a3ab7b0fb` |
| `sl_reflex.h` | 10565 | `3b623a1189e04a686384d224a58c4ad9974c4e6e3204077676f6ec529475164c` |
| `sl_result.h` | 2535 | `2a0f6c12863bdc00b38910a5ec85d1f083c5671ee817a920afe626ac2a9100f7` |
| `sl_struct.h` | 4839 | `28deda67ea1a74371dd4f33ff4842b7db03b2db007001da6db06f6982297928d` |
| `sl_version.h` | 3641 | `2a43f565b45a07d4a4259dc61038ec93a7fb8ce7cb3509ea1fbeeb217f9a1ce8` |

## Source

- Upstream repository: <https://github.com/NVIDIA-RTX/Streamline>
- Pinned release tag: `v2.14.16`
- Release asset: `streamline-sdk-v2.14.16.zip`
- Asset size: 276016170 bytes
- Asset SHA-256: `32041E51DB0CAB709A271B72A352281B690C2ABBD669A827809401A5DD23956B`
- Upstream paths in the archive: `include/<name>` for the 12 `.h` headers
  listed above, and `license.txt` (archive root) copied to `LICENSE.txt`.

## License

The headers carry the MIT license notice (`Copyright (c) 2022-2024 NVIDIA
CORPORATION. All rights reserved`) and are distributed by NVIDIA under the
NVIDIA Streamline SDK License. The full upstream license text shipped with
this snapshot is in `LICENSE.txt`, and the canonical copy lives at
<https://github.com/NVIDIA-RTX/Streamline/blob/main/license.txt>.

Copyright and all rights in these files remain with NVIDIA Corporation. This
project claims no ownership over them and adds no terms of its own.

The license text covers this project's use as follows:

- The headers are **not** compatible with this project's GPL-3.0-or-later.
  The GPL covers the rest of the repository; it does not, and cannot, extend
  to these headers.
- The upstream `license.txt` also contains a separate notice for
  `sl_nvperf.h` and `sl_nvperf.dll` (NSight Perf SDK); neither file is present
  in this directory.

## Why they are in the repository

They are a **build dependency only**, for the optional NVIDIA Streamline
DLSS-G / Reflex integration (`DX11FSRBRIDGE_ENABLE_NGX`). Keeping them here
means a fresh checkout builds the same thing the release package ships, with
no network fetch and no silent downgrade to a backend-less build.

They are declarations only: type definitions, enum values, function-pointer
typedefs, and API declarations. No NVIDIA binary or implementation is
present. The runtime implementation (`sl.interposer.dll`, `sl.common.dll`,
`sl.dlss_g.dll`, `sl.reflex.dll`, `sl.pcl.dll`, `nvngx_dlssg.dll`) is
distributed only with the local release / marketplace packages under
`payload\NVIDIA\Streamline\` and is never committed to this repository;
nothing from the SDK is linked.

## Integrity

The files in this directory must stay **byte-identical** to the upstream
v2.14.16 archive. `.gitattributes` marks them `-text`: no end-of-line or
encoding conversion is applied on checkout. Without that, `core.autocrlf`
would rewrite the line endings on a fresh clone and the SHA-256 values above
would no longer match upstream.

Editing these headers by hand is not supported: any byte change breaks the
upstream correspondence. Re-fetch `streamline-sdk-v2.14.16.zip`, verify the
archive SHA-256 above, and copy the files verbatim if a refresh is needed.
