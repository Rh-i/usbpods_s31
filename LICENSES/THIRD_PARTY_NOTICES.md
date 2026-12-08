# Third-party notices

This repository combines USBPods S31 code derived from the upstream
USBPods-Pico2W project with third-party components. The GPL-3.0-only terms
and the upstream GPLv3 section 7 link exception are in `LICENSE`,
`LICENSES/GPL-3.0-EXCEPTIONS.md` and `LICENSES/`. Third-party components keep their own
licenses. Commercial distribution still needs the third-party licenses below,
including a BlueKitchen BTstack license.

| Component | Location | License / notice |
|---|---|---|
| BlueKitchen BTstack | `firmware/third_party/btstack` | BlueKitchen license; clause 4 restricts use to personal/non-commercial purposes. Full text: `LICENSES/BTstack.txt`. Commercial use requires a BlueKitchen commercial license. |
| Fraunhofer FDK AAC | `firmware/third_party/fdk-aac` | Fraunhofer FDK AAC license; full text: `LICENSES/FDK-AAC.txt`. AAC patent licensing is separate (Via/Fraunhofer or patent owners). |
| Sony LDAC / ldacBT | `firmware/third_party/ldacBT` | Apache License 2.0 (`LICENSES/Apache-2.0.txt`); LDAC codec patent rights are separate. |
| Savitech LHDC V5 wrapper | `firmware/third_party/lhdcv5`, `firmware/components/lhdc` | AOSP Apache License 2.0 headers; local Rust port is provided under the same terms (`LICENSES/LHDC-NOTICE.txt`). LHDC codec/patent licensing is separate. |
| TinyUSB | `firmware/managed_components/espressif__tinyusb` | MIT (`LICENSES/TinyUSB-MIT.txt`). |
| ESP-IDF / managed components | ESP-IDF install, `firmware/managed_components` | Apache License 2.0 and component-specific notices; not vendored in this repository. |

`firmware/managed_components/` is managed by the ESP-IDF component manager and is
normally not committed. `dependencies.lock` records the resolved versions.

## Commercial use

Do not use this repository or a firmware built from it for a commercial
product without:

1. a commercial license from BlueKitchen for BTstack;
2. appropriate AAC, LDAC and LHDC patent/codec licenses;
3. review of all third-party notices above.

This notice is not legal advice; consult the respective licensors for a
commercial release.
