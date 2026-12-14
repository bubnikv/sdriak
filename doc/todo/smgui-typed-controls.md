# Further SmGui typed controls

RTL-TCP uses typed Host, Port, and Raw IQ settings. Play waits for the server to accept the startup drafts. SpyServer and RFSpace use typed Host and Port settings, and Connect waits for their acceptance. Other controls in these menus and other source menus can continue to use SmGui.

## Before the next migration

- Check the existing flows on Android with the keyboard open. Edit an endpoint, press Connect or Play while a field still has focus, and verify that the action uses the accepted values. Check that Escape restores the value from the start of the edit and that a rejected edit stays visible for correction.
- Repeat the three flows with real receivers and a delayed server reply. The Windows build, session tests, and headless loopback checks passed with simulated receivers.
- Pick the next control based on an observed problem. Mirisdr receiver selection is a candidate if a refresh can change what a queued selection points to. Reuse its existing receiver key for the option value, and test that a selection still targets the same receiver after reordering or reports that the receiver disappeared. The custom sample-rate field already has bounds and validation feedback.

## What to preserve

- Keep each control and action ID stable across label changes. When an action depends on edits, declare the required IDs and test ordering and rejection.
- Keep server validation authoritative. Use the existing typed edit result and draft handling when a new source needs them.
- Track the release boundary for any new wire record. The current handshake checks the protocol major version, so an earlier 2.0 build can pass the handshake and then fail to read a newer menu record. Deploy matching client and server builds. If independent upgrades become a requirement, negotiate the new record or bump the protocol version.

Waiting to migrate is low risk. The current client handles both typed and ordinary SmGui controls. While a source still uses positional choices, a delayed selection can retain that limitation. A later migration can address the affected control without requiring changes in the other modules.

[Typed control definitions](../../core/src/signal_path/source_controls.h) · [Protocol handshake](../../core/src/server_protocol.h) · [Mirisdr receiver refresh](../../source_modules/mirisdr_source/src/main.cpp)
