# Building Amity locally

This guide prepares a macOS or Linux computer to build Amity firmware. Windows users can use Ubuntu 24.04 in WSL2: keep the checkout in the Linux home directory, then copy the generated image to Windows for flashing through its COM port.

The downloadable releases already contain firmware and a standalone setup tool. Local builds need Git, Bash, Python 3.11 or newer supported by the SDK, CMake 3.22 or newer, and Go 1.23 or newer. The first SDK checkout and firmware build can take a while and require Internet access.

## 1. Install prerequisites

### Ubuntu 24.04

Install Go 1.23 or newer using the [official Go installation instructions](https://go.dev/doc/install). Install the remaining dependencies:

```sh
sudo apt-get update
sudo apt-get install --yes --no-install-recommends \
  git wget flex bison gperf gcc g++ pkg-config cmake ninja-build ccache \
  curl unzip python3-venv python3-dev python3-pip libffi-dev libssl-dev \
  dfu-util libusb-1.0-0 libdbus-1-dev libglib2.0-dev libavahi-client-dev \
  libgirepository1.0-dev libcairo2-dev libreadline-dev libevent-dev default-jre
```

### macOS

Install the Xcode command-line tools and [Homebrew](https://brew.sh/), then:

```sh
xcode-select --install
brew install python@3.11 cmake ninja dfu-util ccache go
export PATH="$(brew --prefix python@3.11)/libexec/bin:$PATH"
```

Use the existing command-line tools if they are already installed. Confirm that `python3 --version` reports Python 3.11 or a newer version supported by the SDK, and that `go version` reports at least 1.23.

## 2. Get the Amity source

```sh
git clone https://github.com/retsyx/amity-esp32.git
cd amity-esp32
bash
```

To build a released version, run `git checkout RELEASE_TAG`, replacing `RELEASE_TAG` with the release’s tag, such as `v0.1.49`, before continuing. Otherwise, the build uses the checked-out development source.

Keep this Bash session open for the following steps. The setup commands below install SDKs inside the checkout’s `.cache` directory and use the exact versions recorded in its `SDK_VERSIONS.txt`.

## 3. Install the SDKs

```sh
export IDF_PATH="$PWD/.cache/esp-idf"
export ESP_MATTER_PATH="$PWD/.cache/esp-matter"
export IDF_TOOLS_PATH="$PWD/.cache/espressif"
mkdir -p .cache

AMITY_IDF_REF=$(awk '/^ESP-IDF / { print $NF }' SDK_VERSIONS.txt)
AMITY_MATTER_REF=$(awk '/^ESP-Matter:/ { print $NF }' SDK_VERSIONS.txt)
AMITY_CHIP_REF=$(awk '/^ConnectedHomeIP:/ { print $NF }' SDK_VERSIONS.txt)

git clone https://github.com/espressif/esp-idf.git "$IDF_PATH"
git -C "$IDF_PATH" checkout "$AMITY_IDF_REF"
git -C "$IDF_PATH" submodule update --init --recursive --depth 1 --jobs 4

git clone https://github.com/espressif/esp-matter.git "$ESP_MATTER_PATH"
git -C "$ESP_MATTER_PATH" checkout "$AMITY_MATTER_REF"
git -C "$ESP_MATTER_PATH" submodule update --init --depth 1 connectedhomeip/connectedhomeip
AMITY_CHIP_PATH="$ESP_MATTER_PATH/connectedhomeip/connectedhomeip"
test "$(git -C "$AMITY_CHIP_PATH" rev-parse HEAD)" = "$AMITY_CHIP_REF"

AMITY_HOST_PLATFORM=linux
if [ "$(uname -s)" = Darwin ]; then AMITY_HOST_PLATFORM=darwin; fi
(cd "$AMITY_CHIP_PATH" && python3 scripts/checkout_submodules.py \
  --platform esp32 "$AMITY_HOST_PLATFORM" --shallow --jobs 4)

"$IDF_PATH/install.sh" esp32s3
source "$IDF_PATH/export.sh"
"$ESP_MATTER_PATH/install.sh" --no-host-tool
```

If you already have those exact SDK versions installed elsewhere, set `IDF_PATH` and `ESP_MATTER_PATH` to their locations instead of cloning them again. Set `IDF_TOOLS_PATH` to the matching installed tools directory as well, typically `~/.espressif`, or run the SDK installation steps for your chosen tools directory. SDK setup help is available in Espressif’s [ESP-IDF guide](https://docs.espressif.com/projects/esp-idf/en/stable/esp32s3/get-started/) and [ESP-Matter guide](https://docs.espressif.com/projects/esp-matter/en/latest/esp32/developing.html).

## 4. Build the firmware and setup tool

From the Amity repository root in the same Bash session:

```sh
source tools/env.sh
idf.py set-target esp32s3
idf.py build provisioning-package
(cd amity-provision && CGO_ENABLED=0 go build -trimpath -o ../build/amity-provision-native .)
```

| Output | Purpose |
|---|---|
| `build/amity-firmware.zip` | Input to the setup tool for a fresh installation |
| `build/amity-update.bin` | One browser update file containing the release manifest, optional publisher signature and exact image |
| `build/amity.bin` | Raw application image for inspection and debug tooling |
| `build/amity-partition.bin` | Application and release metadata used by `idf.py flash` and the provisioning package |
| `build/amity-provision-native` | Setup tool for the build computer |

The default board profile keeps the existing GPIO1/GPIO2 HDMI adapter mapping and GPIO4 setup/reset button. For a custom development carrier, run `idf.py menuconfig` and select **Amity board profile → Development carrier**. Its default isolated CEC GPIO assignments use the standard XIAO ESP32-S3 edge headers:

| HDMI adapter | Front GPIO | XIAO pin | Back GPIO | XIAO pin |
| --- | --- | --- | --- | --- |
| 1 | 1 | D0 | 2 | D1 |
| 2 | 5 | D4 | 6 | D5 |
| 3 | 7 | D8 | 8 | D9 |
| 4 | 9 | D10 | 44 | D7 / RX |

These defaults leave GPIO4 / D3 available for the setup/reset button, avoid strapping GPIO3 / D2, and avoid GPIO43 / D6 / TX because ROM boot output can drive it before the firmware starts. GPIO44 / D7 / RX supports ordinary bidirectional GPIO; keep UART0 unused on that pin. The standard headers provide four adapter pairs under these constraints. [Seeed pinout](https://wiki.seeedstudio.com/xiao_esp32s3_pin_multiplexing/), [ESP32-S3 boot and UART behavior](https://www.espressif.com/sites/default/files/documentation/esp32-s3_datasheet_en.pdf).

Override these assignments in menuconfig to match the carrier, or set both GPIOs of an unused adapter to `-1`. Saved assignments, including explicit `-1` values, take precedence over these defaults. Configure the optional active-low setup/reset button GPIO if the carrier needs the physical setup gesture; it defaults to disabled. There are no separate adapter-presence inputs. Configured CEC wires remain usable; actual CEC responses and command ACKs determine communication results. The CEC wires use external pull-ups with the internal GPIO pulls disabled.

GPIO mapping is included in the firmware identity, so an update for a different profile or mapping is rejected. Use a separate build directory for each carrier mapping and qualify its electrical behavior and simultaneous CEC timing before use.

`sdkconfig.development-4t` selects the development carrier with these four default adapter pairs and the setup/reset button on GPIO4, as used by the functional test bench. CI builds it alongside the default profile, and each release attaches its firmware as the `amity-development-4t…` assets. To build it locally:

```sh
idf.py -B build-4t -D SDKCONFIG=build-4t/sdkconfig \
  -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.development-4t" set-target esp32s3
idf.py -B build-4t -D SDKCONFIG=build-4t/sdkconfig build provisioning-package
```

To prepare a fresh device:

```sh
./build/amity-provision-native --hostname living-room --generate-password \
  --out living-room build/amity-firmware.zip
```

Continue with [USB installation and onboarding](README.md#initial-install-over-usb). Flash the generated `living-room/amity-provisioned.bin` at address `0x0`; a plain `idf.py flash` does not prepare a fresh device’s pairing credentials.

In a new Bash session, set `IDF_PATH`, `ESP_MATTER_PATH`, and `IDF_TOOLS_PATH` to the locations used during setup before sourcing `tools/env.sh`. Once an existing build is configured, use `idf.py build provisioning-package` for subsequent builds; `set-target` resets the build configuration.

## Current saved format during development

Firmware reads and writes only the current saved configuration format (numeric version 4) and current storage wrapper (numeric version 2). Earlier development formats are not decoded or migrated. Missing, malformed and unsupported format versions fail explicitly; blank storage creates an empty current-format document directly. Version checking and transaction boundaries remain available for a future deliberate format change after release.

The source API and HTTP routes have versionless names, including `config_store::Configuration` and `/api/config`. Numeric format metadata is still validated. Existing valid current-format records keep their bytes, identities and journal markers. Normal application updates preserve factory provisioning and independent pairings/settings; never use a full fresh-install provisioned image for those updates.

## Development and release checks

Run the local checks after SDK setup and a firmware build:

```sh
sh tests/run_host_tests.sh
```

It builds and runs every host test in parallel with CTest and reports each failure. `sh tests/run_host_tests.sh standalone` runs only the tests that need no ESP-IDF checkout, managed components or firmware build output.

Tests labelled `race` also run under ThreadSanitizer in a separate build: `cmake -S tests -B test-results/race -G Ninja -DAMITY_HOST_SANITIZER=thread`, then `cmake --build test-results/race` and `ctest --test-dir test-results/race -L race`.

C++ tests that build whole firmware files take the ESP-IDF APIs from shared fakes with the SDK's constants and layouts: `tests/core_fakes` (FreeRTOS on a scripted clock, timers, logs, heap, image headers), `tests/crypto_fakes` (PSA Crypto over OpenSSL) and `tests/web_request_fakes` (the HTTP server). `tests/sdk_parity` lists those constants and layouts, and `sdk_fake_parity_test.py` checks each against the pinned SDK headers with the firmware's compiler and flags. Tests that need real TLS link ESP-IDF's pinned Mbed TLS instead, which `tests/cmake/host_mbedtls.cmake` builds once for the host. A firmware file a test does not build is replaced by its library in `tests/component_seams`, whose functions record each call and fail the test unless the test installed a behaviour. Pinned SDK functions that cannot build whole on the host are copied from the SDK at build time by `tests/extract_sdk_functions.py`, each behind a `#line` directive that names its SDK file.

A C++ test that replaces a Python test compiling slices of firmware code must catch everything the old test caught. `python3 tools/check_test_mutants.py tests/mutants/<test>.json` applies each mutant in the manifest, a small deliberate break in a firmware source, to a copy of the tree under `test-results/` and expects the tests to fail. `--baseline --ref <commit> --json old.json` runs the same mutants against the replaced test, and `--require-kills old.json` then fails unless the new test catches at least those. The **Mutation tests** workflow runs every manifest when started by hand, and weekly when the repository variable `AMITY_WEEKLY_MUTANTS` is `true`.

`python3 tools/compare_test_coverage.py --old <CTest regex> --new <CTest regex>` runs the old test from `HEAD` and the new one from the work tree with clang source-based coverage, and fails unless the new test executes every firmware line the old one did.

`python3 amity-provision/build_release.py` builds setup-tool archives for macOS, Windows, and Linux, in both Intel/AMD and ARM64 versions. The GitHub **Build firmware** workflow uses the same SDK pins. A newly pushed `v*` tag triggers **Release firmware**, which verifies that the tag’s version matches `PROJECT_VER` and publishes the firmware, setup-tool archives, installation README, and checksums as GitHub Release assets.

Technical reference: [hardware pins](main/board_pins.h).

## Adding Amity devices

**Amity devices → Add** on the main adds a physically authorized unclaimed board. It uses ephemeral key exchange and encrypted messages; no separate Add code is generated or provisioned.
