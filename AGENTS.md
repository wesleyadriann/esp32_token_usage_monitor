rdui# AGENTS.md

Guidance for AI agents and contributors working on **ESP32 Token Usage Monitor**.

## Project intent

This is a small, experimental firmware project for an ESP32-C3 SuperMini with an SSD1306 128x32 I2C OLED. It exposes a local web dashboard and currently experiments with retrieving ChatGPT usage-window information.

The project should remain understandable and lightweight. Prefer small, incremental changes over architectural rewrites.

## Repository map

- `token_usage.ino` — firmware entry point, Wi-Fi, HTTP server, OAuth/PKCE flow, token persistence, usage retrieval, and OLED rendering.
- `web_page.h` — embedded HTML, CSS, and JavaScript for the local dashboard.
- `root_ca.h` — TLS trust anchors used by HTTPS requests.
- `README.md` — setup, dependencies, limitations, and operational guidance.
- `secrets.h` — local-only credentials/configuration; must never be committed.

Before changing behavior, inspect the relevant existing code and README. Keep documentation aligned with the implementation.

## Working principles

1. **Preserve the working proof of concept.** Do not migrate frameworks, split the firmware into a large architecture, or introduce an abstraction layer unless the task explicitly requires it.
2. **Make focused changes.** Keep each change small, reviewable, and related to the issue being addressed.
3. **Follow existing conventions.** The firmware currently uses Arduino-style `.ino` and `.h` files. Do not introduce PlatformIO, ESP-IDF components, FreeRTOS tasks, or a new build system as part of an unrelated change.
4. **Be explicit about uncertainty.** Distinguish code inspection from successful compilation, hardware testing, and live service validation.
5. **Optimize for the ESP32-C3.** Consider RAM, flash, stack use, blocking calls, TLS buffers, and response sizes. Avoid unnecessary dynamic allocation and large temporary copies.
6. **Keep dependencies minimal.** Add a library only when it materially improves correctness or maintainability. Document any new dependency and why it is needed.
7. **Do not silently change user-facing behavior.** Preserve existing routes, API response shapes, display layout, and configuration unless the task calls for a change.

## Firmware and embedded best practices

### Main loop and responsiveness

- Keep `loop()` responsive. Avoid long delays, busy-wait loops, and repeated reconnect attempts on every iteration.
- Use `millis()`-based scheduling for periodic work where practical.
- Ensure periodic jobs do not overlap or trigger duplicate network requests.
- Avoid blocking network operations in frequently executed display/UI paths.
- Initialize network-dependent services exactly once and make startup/recovery paths safe to call more than once where necessary.

### Wi-Fi and network lifecycle

- Treat Wi-Fi as intermittent: boot without an access point, disconnection, and later recovery must be handled.
- Keep the device in a useful local state while disconnected; report connection state on the OLED/dashboard.
- Use bounded retry intervals or backoff rather than tight reconnect loops.
- Do not assume the IP address remains constant after reconnecting.
- Do not expose the HTTP server to the public internet. Do not recommend port forwarding.

### Memory and parsing

- Bound response sizes and handle allocation/deserialization failures.
- Validate HTTP status codes before parsing response bodies.
- Handle missing, `null`, malformed, and unexpected JSON fields safely.
- Prefer a small, maintained JSON parser (for example, ArduinoJson) over increasingly complex string-search parsing when changing JSON handling.
- Avoid copying large JSON documents or strings when references/views are sufficient and safe.
- Do not assume remote response schemas are stable.

### HTTP and TLS

- Use HTTPS with certificate validation for remote services. Never disable TLS verification as a workaround.
- Keep trust anchors maintainable and document their source and update process.
- Apply finite connection/read timeouts and handle timeout, DNS, TLS, and HTTP errors distinctly where practical.
- Release HTTP/network resources on every success and error path.
- Never log authorization codes, access tokens, refresh tokens, passwords, or complete credential-bearing URLs.

### OLED and web UI

- Keep display updates lightweight and avoid redrawing more often than needed.
- Clearly distinguish current, stale, loading, unauthenticated, and error states.
- The OLED refresh cadence is not the same as the remote usage-fetch cadence.
- Keep the embedded web UI self-contained unless there is a clear reason to add external assets or services.
- Preserve accessibility and responsive behavior in the dashboard.

## Authentication, secrets, and security

- ChatGPT authentication and usage retrieval currently rely on undocumented/private endpoints and a client identifier observed in a third-party implementation. This is experimental, not an official or supported public API. Endpoints, scopes, client identifiers, and response formats may change or stop working.
- Do not describe this integration as officially supported by OpenAI or imply affiliation.
- Never commit `secrets.h`, Wi-Fi credentials, OAuth authorization codes, access tokens, refresh tokens, or exported authentication data.
- Keep sensitive values out of Serial logs, OLED output, API responses, issue descriptions, and test fixtures.
- NVS/Preferences storage must not be described as encrypted unless flash/NVS encryption is actually configured and verified.
- Local subnet checks, `Origin` validation, and custom headers are defense-in-depth only; they are not user authentication.
- Treat the local dashboard and callback handling as sensitive. Document the LAN threat model and avoid arbitrary-origin acceptance.
- Do not add telemetry, remote control, or external services without an explicit requirement.

## OAuth and token lifecycle

- Preserve PKCE S256, `state` generation/validation, and single-use callback handling.
- Validate callback parameters and reject mismatched or expired state.
- Do not weaken token validation or refresh behavior to make a test pass.
- Handle expired access tokens and refresh failures explicitly; never assume refresh always succeeds.
- Do not persist temporary authorization codes or PKCE verifiers beyond their required lifecycle.
- Keep token-related error messages useful but free of secrets.

## Changes to the code

- Prefer clear, descriptive names and small functions.
- Check return values from Wi-Fi, HTTP, JSON, Preferences, and display operations where APIs provide them.
- Use constants for repeated timeouts, polling intervals, buffer sizes, and endpoint paths.
- Keep comments focused on non-obvious constraints and reasons, not restating each line.
- Avoid unrelated formatting churn.
- Update `README.md` when setup, dependencies, security posture, endpoints, or supported behavior changes.

## Validation expectations

For every change:

1. Inspect the relevant code and current README instructions first.
2. Review the diff for accidental changes and secret exposure.
3. Compile using the project's documented Arduino/ESP32 environment when available.
4. If hardware is available, test on the ESP32-C3 SuperMini and SSD1306 display.
5. State exactly which checks were performed. Never claim a compile or hardware test passed unless it was actually run.

Useful manual regression scenarios include:

- Boot with Wi-Fi available and unavailable.
- Restore Wi-Fi after a disconnect without rebooting.
- Open the dashboard using the documented device URL.
- Exercise the API routes and verify rejected origins remain rejected.
- Complete OAuth callback handling with valid and invalid `state`.
- Verify token refresh and credential persistence across reboot.
- Fetch usage data, handle malformed/partial responses, and display stale/error states.
- Disconnect the account and verify stored credentials are cleared as intended.
- Confirm TLS failures are reported without disabling certificate verification.

## Scope and roadmap discipline

Work on the current project in this order unless the maintainer requests otherwise:

1. Make Wi-Fi startup and recovery reliable.
2. Add scheduled usage polling and stale-data indication.
3. Validate OAuth refresh and persistence behavior on hardware.
4. Improve JSON parsing and error handling.
5. Review the local web interface threat model.
6. Investigate additional providers (such as GitHub Copilot CLI) separately before integrating them.

Do not build a generic provider/plugin framework prematurely. First establish which providers expose usable, documented data and what their authentication constraints are. Keep provider-specific experiments isolated until there is a concrete need for shared abstractions.

## Agent workflow

- Work only on the requested scope.
- Do not merge pull requests, force-push, rewrite history, or change repository settings unless explicitly asked.
- Do not close issues merely because code was changed; report the relevant PR and validation status.
- If requirements conflict with these guidelines, explain the trade-off and follow the maintainer's explicit direction.
- When blocked by missing hardware, credentials, undocumented APIs, or unavailable build tooling, say so and provide the next practical verification step.
