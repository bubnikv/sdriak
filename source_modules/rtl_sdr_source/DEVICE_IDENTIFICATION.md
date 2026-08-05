# RTL-SDR Device Identification

## Status

This branch captures work in progress and design notes. The device-identification
change is not ready to merge. In particular, configuration migration, duplicate
serial handling, and opening a device by its identity remain unresolved.

## Problem

The original RTL-SDR source used the rendered Combo label as both the persisted
device selection and the key below `devices`. The label contains an ImGui
`##N` suffix derived from the current enumeration index. Hot-plugging or changing
USB enumeration order can therefore change the identity used for both selection
and settings.

Three different concepts need to remain separate:

- The display label, including its UI-only hidden suffix.
- The preferred device identity persisted in configuration.
- The currently active device, which may be a temporary fallback.

The current work introduces serial-based keys when a nonempty USB serial string
is available, an explicit index/name fallback otherwise, and a small
`DeviceSelection` class that keeps the preferred key and active `(key, id)` pair
consistent. Automatic fallback selection preserves the preferred key.

The USB string buffers are also initialized before probing so a failed descriptor
read cannot reuse data from the preceding device.

## Unresolved Issues

### Configuration migration

Existing configurations use:

```json
{
  "device": "Vendor Product [serial]##0",
  "devices": {
    "Vendor Product [serial]##0": {
      "sampleRate": 2400000
    }
  }
}
```

The current code reads `selectedDevice` and stores settings under the new device
key, but it does not migrate the legacy `device` field or the legacy settings
subtree. Upgrading therefore selects a fallback and seeds new default settings.

Migration should be idempotent, should not overwrite an existing new-format
subtree, and should retain ambiguous legacy data rather than merging it.

### Duplicate serial numbers

Two devices with the same nonempty USB serial currently receive the same
`serial:<value>` key. Their settings collide, and resolving the key selects the
first enumerated device.

Serial occurrence counts should be computed after enumeration. A serial should
be considered stable only when it occurs exactly once. Missing or duplicate
serials require an explicitly unstable disambiguator such as the enumeration
index, with the limitation documented to the user and in the configuration.

### Cached enumeration index

The active ID currently doubles as the librtlsdr enumeration index. The index may
refer to a different dongle if USB enumeration changes between selection and
stream start.

Airspy avoids this class of error: its UI keeps an index, but `airspy_open_sn()`
opens the receiver using the selected serial. librtlsdr only provides
`rtlsdr_open()` by index, but for a unique serial we can resolve the current index
with `rtlsdr_get_index_by_serial()` immediately before opening. Because that API
returns the first matching serial, it must not be used as the duplicate-serial
solution.

After opening, `rtlsdr_get_usb_strings()` can verify that the actual serial still
matches the intended serial. This closes most of the race between resolving an
index and opening it.

### Android identity

Android currently uses the single key `android-usb`, matching the existing
one-device lease model. The bundled librtlsdr supports reading USB strings from a
device opened with `rtlsdr_open_sys_dev()`. It may therefore be possible to derive
the serial after opening the Android file descriptor, compare it with the
preferred key, and treat a different attached dongle as a temporary fallback.

### Devices without reliable serials

Manufacturer, product, and recognized device name are descriptive rather than
unique. They can validate that an opened fallback is broadly the expected model,
but they cannot distinguish two identical no-serial dongles. Without a stable USB
topology identifier from the backend, a stable physical identity cannot be
created for these devices.

## Possible Implementation Shape

A module-local record would remove the current parallel arrays and distinguish
the UI position from the open locator:

```cpp
struct RtlSdrDevice {
    int enumerationIndex;
    std::string displayName;
    std::string rawSerial;
    std::string identityKey;
    bool hasUniqueSerial;
};
```

An `openDevice(const RtlSdrDevice&, rtlsdr_dev_t**)` method could then be used for
both capability probing and streaming:

1. Resolve a unique raw serial to the current librtlsdr index.
2. Use the explicit enumeration fallback only when no stable identity exists.
3. Open the device.
4. Read the opened device's USB strings and validate the serial when applicable.

`DeviceSelection::activeId()` would remain the index into the module's device
record vector, not a persistent librtlsdr index.

## Factoring Scope

Separating preferred and active selection into `DeviceSelection` is useful and
small enough to understand locally. A larger generic selector that owns catalog
storage, configuration, migration, activation callbacks, and hot-plug policy was
considered overkill because source SDKs differ in discovery and failure behavior.

If several modules later converge on identical code, the reasonable common
building blocks would be limited to a device entry (`key`, `label`, vendor value),
non-throwing preferred-key resolution, duplicate-key detection, and Combo text
generation. Stable-key construction, migration, device opening, and error handling
should remain module-specific.

## Options for Resuming Work

### Option A: Minimal completion

- Keep the parallel device arrays.
- Add serial occurrence counting.
- Implement legacy configuration migration.
- Resolve unique serials immediately before start and verify after opening.

This minimizes code movement but leaves identity data spread across parallel
containers.

### Option B: Module-local device records

- Introduce `RtlSdrDevice`.
- Use one vector for labels, keys, raw serials, and current enumeration indices.
- Add the shared probe/start `openDevice()` path.
- Implement migration against legacy aliases stored or derived per record.

This is the preferred direction because it makes the identity and opening rules
explicit without introducing a cross-module framework.

### Option C: Cross-module helper

- First complete RTL-SDR and convert two or three serial-based source modules.
- Factor only code that is demonstrably identical after those conversions.

This should be deferred until repetition is visible in completed implementations.

## Verification of the Captured State

- `git diff --check` passes.
- The `rtl_sdr_source` target builds successfully with MSVC RelWithDebInfo when
  the Visual Studio compiler environment is initialized.
