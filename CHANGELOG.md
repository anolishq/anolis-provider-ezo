# Changelog

All notable changes to `anolis-provider-ezo` are documented in this file.

## [Unreleased]

## [0.8.0] - 2026-12-28

0.8.0 is a minor release because a machine that ran with 0.7.0 can now fail to
start, in the first two cases below. I know of no other configuration that ran
and no longer does.

Upgrade notes for operators:

- **Two providers on one address stop the start-up.** ezo now names its bus as
  configured and as it resolves, so the runtime sees that `/dev/i2c-1` and a
  symlink to it are one adapter (#165). When the other provider is the one that
  uses the symlink, it has to name the resolved path too, as bread does from
  0.14.0. Give each device its own address, or configure it in one provider.
- **A `hardware.bus_path` with whitespace stops the start-up**, such as a stray
  space in `"/dev/i2c-1 "` (#137). With 0.7.0 such a path to a device that does
  not exist left ezo without devices and the rest of the machine running. Run
  `anolis-provider-ezo --check-config <file>` with 0.8.0 before upgrading.
- **The poll that overran once a minute no longer does** with a pH and a DO probe
  at a `polling.interval_ms` of 2500 (#190). This was tested with mock probes that
  take as long as real ones, not yet on hardware. If the runtime still logs
  `Poll of provider ... took longer than interval` about every 60 s, report it on
  #190.
- **A bus ezo cannot open is reported with its reason.** Every device is excluded
  and `provider.message` says why.

### Changed

- In mock mode, a device's `io_ok` counts its bus transactions, as on hardware.
  It was always 0.
- Provider SDK 0.9.0 and with it anolis-protocol 1.11.0. Requests are handled
  on a thread of their own, still one at a time and in arrival order. The
  provider does not offer capability `will`.
- A release appears only once all its files are attached. It used to be
  published first, and `SHA256SUMS` left out the arm64 tarball until a later
  step replaced it, so an arm64 install in between failed.
- Releases no longer include `manifest.json` and `manifest-linux-arm64.json`.
  `SHA256SUMS` has the same checksums, and now covers the config schema
  files too.
- A release fails when a binary lacks the hardening its compiler adds by
  default: a position-independent executable, full RELRO, a non-executable
  stack, the stack protector and fortified libc calls (anolishq/anolis#97).
  The released binaries have all of these. The dry run on a pull request
  checks them too.

### Documentation

- `docs/health-metrics.md` documents each device's health counters. The
  transport counters count raw I2C transactions, and only electrical failures
  reach `io_failed`. The sample and call counters cover unusable replies. The
  provider SDK's metrics contract had carried this as an ezo example, and no
  longer names providers.

### Fixed

- The compensation read-back that runs about once a minute (#146) reads one
  value per check, not all of them (#190). A poll waits for it, so with a pH and
  a DO probe one poll a minute waited for four more queries and overran a
  2500 ms interval. Each value is still read about once a minute, and the checks
  of a few probes do not fall on one poll. After a power cut the DO compensation
  signals can for up to a minute show some values from before it and some from
  after.
- When the provider starts but the host cannot serve its bus, or the bus does
  not open, `GetHealth` gives the reason in `provider.message`, such as
  `host requirements unmet: i2c.bus_present: /dev/i2c-1 does not exist`. It said
  `startup degraded: N of N devices failed to initialize`.
- A `hardware.bus_path` with whitespace, such as `mock://a b`, fails
  `--check-config` and the config schema now says why (#137). It passed both.
  The provider then exited at startup when the claim key refused it, or, for a
  device that does not exist, ran without devices. A device
  whose claim key is refused at startup, as for a symlink that resolves to a
  name with whitespace, is excluded with the reason; the provider stays up.
- A bus that the host check passes but that fails to open at startup now
  excludes every configured device with the open failure as its reason, as an
  unmet host requirement does. Readiness reported no failed devices in that
  state, and health's `excluded_devices` disagreed with its own
  `startup_failed_devices` (#139).
- Each device now publishes every claim key the SDK gives for its address: the
  key for `bus_path` as configured and, when it differs, the key for the path it
  resolves to. A provider that names the same adapter through a symlink now
  collides with ezo at the runtime's claim check instead of sharing the address
  (#165).
- The `hardware.sample_interval_ms` help no longer contradicts its default. It
  said to set the field to the runtime's `polling.interval_ms`, whose default is
  500 ms, while the field defaults to 2500 ms. It now says the default assumes a
  poll slower than a pH read (900 ms), and to set the field when the runtime
  polls faster. The default is unchanged (#132).

## [0.7.0] - 2026-11-11

0.7.0 is a minor release because a call ezo used to run can now be refused: the
SDK it builds on, now 0.7.0, refuses a call whose `CallRequest.deadline` has
passed, and one carrying a number whose type tag and field disagree. A
configuration written for 0.6.0 runs unchanged.

Upgrade notes for operators:

- **Calls through the anolis runtime are unchanged.** The runtime sends no
  deadline and checks every call against the same spec ezo declares.
- **A client that talks ADPP to ezo directly** gets `CODE_DEADLINE_EXCEEDED` for
  a call past the deadline it sent, and `CODE_INVALID_ARGUMENT` for a number
  whose type tag and field disagree, which ezo read as zero and ran: a
  `temperature_c` tagged double but carried as an int64 set the compensation
  to 0 C. A call with several bad arguments can get a different code than
  before.
- **Health counts only calls that reach ezo.** A call the SDK refuses no longer
  raises `call_failure_count` or `call_failure_total`, or changes the
  `last_call_*` keys; a device no call has reached reports none of them. A
  call that succeeds after its deadline counts as a success in
  `call_success_count` while its client is told `CODE_DEADLINE_EXCEEDED`.

### Changed

- anolis-provider-sdk 0.3.0 -> 0.7.0. What a client of ezo sees:
  - A call's arguments are checked against the function's declared spec
    before ezo's handler runs (semantics §8.3). Ezo's handler already checked
    the same spec, so the same calls are refused, except a number or bool
    whose type tag and field disagree: ezo checked only the tag, read the
    field as zero and ran the call, and the SDK refuses it. A call with
    several bad arguments can get a different code, because the SDK checks in
    declared order and ezo checked in the order the arguments arrived. A
    refused call no longer reaches the handler, so the device's health does
    not count it: `call_failure_count` and the provider's
    `call_failure_total` do not rise, and the `last_call_*` keys keep the
    previous call's values. The
    anolis runtime checks calls against the same spec before sending them.
  - Hello advertises `supports_deadlines` (semantics §8.4). A call whose
    deadline has already passed is `CODE_DEADLINE_EXCEEDED` before it reaches
    a device, and a malformed deadline is `CODE_INVALID_ARGUMENT`; neither is
    counted in the device's health. A call that succeeds after its deadline
    is also answered `CODE_DEADLINE_EXCEEDED`, with `side_effects = possible`
    and no results; one that fails keeps its own error. The anolis runtime
    sets no deadline, so this reaches only a client that sends one.
  - A reply over the 1 MiB frame cap is answered `CODE_RESOURCE_EXHAUSTED`,
    and ezo keeps serving instead of exiting. Exit code 4 (a reply that
    failed to serialize) no longer occurs, and 5 means a failed write to
    standard output.
  - The SDK is now Apache-2.0. Ezo stays AGPL-3.0.

  Not taken up here: the I2C claim still uses `i2c::claim_key`, so two
  spellings of one bus path are not yet caught.

- CI conformance harness: anolis-protocol 1.8.0 -> 1.9.0, which gates
  `GetHealth`, fails a crash on `--config-schema` or `--check-host`, checks
  Hello/manifest level agreement at L1 and checks that `--check-config` rejects
  an invalid config.
- CI conformance builds the `ci-linux-release` preset, the one release.yml
  ships, instead of `dev-release`, and the TSan job keys its vcpkg cache as
  `x64-linux-tsan`. Both jobs saved the x64-linux-static vcpkg cache while
  building other triplets (`dev-release` builds x64-linux, `ci-tsan`
  x64-linux-tsan). When one of them saved it first, clang-tidy and valgrind
  restored a cache without their packages and built them again on every run
  until the cache key next changed. Conformance's timeout goes from 30 to 45
  minutes: it now saves that cache, a cold build takes about 24 minutes, and
  a run that times out saves nothing.

## [0.6.0] - 2026-11-02

0.6.0 is a minor release: pH and DO gain `set_compensation`, and DO
`calibrate` now runs at the default compensation. A configuration written for
0.5.1 runs unchanged.

### Added

- **pH and DO compensation** (#146). `sensor.ezo.ph` and `sensor.ezo.do`
  declare `set_compensation` (function 6): `temperature_c`, required, and for
  DO also `salinity_us_cm` and `pressure_kpa`, each sent when given. It
  is `CATEGORY_CONFIG` with no mode restriction, so an automation can set it.
  New signals report what the probe holds (`T,?`, `S,?`, `P,?`):
  `ph_temperature_compensation_c`, `do_temperature_compensation_c`,
  `do_salinity_compensation_us_cm` and `do_pressure_compensation_kpa`. They are
  read at startup, after each set and about once a minute. A probe found to
  have lost a set value, as after a power cut, gets it sent again, with a
  warning and the `compensation_reapplied_count` health metric.

### Changed

- **DO `calibrate` runs at the default compensation** (#146), as the DO
  datasheet requires: 20 C, salinity 0 and 101.3 kPa, then the values from
  before. If the probe refuses the defaults the calibration is not sent.

## [0.5.1] - 2026-11-02

### Added

- **pH and DO calibration level** (#145, for #90). `sensor.ezo.ph` declares
  `ph_calibration_level` and `sensor.ezo.do` declares `do_calibration_level`:
  the device's answer to `Cal,?` (pH 0 to 3 points, DO 0 to 2). The provider
  reads it at startup and after each successful `calibrate` or
  `clear_calibration`, not on every poll, and each sample carries it. A level
  never read, or whose last read failed, is unavailable rather than 0, so an
  operator sees whether a calibration took without a call result.

## [0.5.0] - 2026-11-01

0.5.0 is a minor release: control calls now fail when the device rejects a
command instead of reporting success, and the new calibration functions rely
on runtime 0.6.0 or later to refuse them outside MANUAL. The config schema
changes only a description.

### Added

- **pH and DO calibration** (#90). `sensor.ezo.ph` and `sensor.ezo.do` declare
  `calibrate` (function 4) and `clear_calibration` (function 5), both
  `CATEGORY_CONFIG` and MANUAL-only. pH `calibrate` takes `point` (`mid`,
  `low`, `high`) and `reference_ph` (0 to 14); DO `calibrate` takes `point`
  (`atmospheric`, `zero`). The provider checks the args itself: an unknown
  point or a non-finite value is `INVALID_ARGUMENT`, a `reference_ph` outside
  0 to 14 is `OUT_OF_RANGE`. `calibrate` waits the driver's calibration time
  (pH 900 ms, DO 1300 ms) and `clear_calibration` a generic command's 300 ms;
  either fails if the device rejects the command. The MANUAL-only restriction needs runtime 0.6.0 or later.

### Fixed

- **Control calls read the device's response code** (#144). After the
  command's wait, `find` and `set_led` now read the code the device left. A
  rejected command (code 2) fails with a message saying so instead of
  reporting success. A device still processing (254) is read again up to 4
  times, 250 ms apart, before the call fails, and no data (255) fails. `sleep`
  is not read back, as the datasheets require.
- **A control call no longer times out on a command the device runs** (#144).
  Its deadline is now at least the command's own wait plus 1.5 s (1.8 s for
  `find` and `set_led`), as a sample read's is, instead of `hardware.timeout_ms`
  alone, which at its default of 300 ms equals `find`'s wait. The
  `hardware.timeout_ms` description now says it bounds how long a call waits
  for its bus job, not the job itself.
- **A bus job that outlasts its deadline no longer writes into memory its
  caller has released** (#138). When a sample, startup probe or control call
  timed out, the call returned while its job kept running on the bus worker,
  and a sample or probe job could then write its result into the returned
  call's stack. That could crash the provider. Each job now
  owns what it reads and writes, and the call keeps the result only when the
  job finishes in time. Timeouts behave as before.

## [0.4.1] - 2026-10-16

### Changed

- `find` is declared `CATEGORY_CONFIG` instead of `CATEGORY_ACTUATE`, like
  `set_led` and `sleep` (#118). It blinks the LED and has no process effect,
  and the capabilities no longer declare it as one that actuates.
- CI: the shared `anolishq/.github` v2 workflows are repinned to `260e6a2`
  and the pinned action digests refreshed. (#123, #126)

## [0.4.0] - 2026-10-09

### Added

- `--check-host <config>` (executable profile v1 §6, anolishq/anolis#318):
  prints what the config needs from the host as a JSON envelope and exits 0
  (nothing unmet), 1 (something unmet) or 2 (invalid config). A `mock://` bus
  needs nothing; a real bus is checked for `i2c.bus_present` and
  `i2c.bus_access` (as the user running the check; `unknown` under root), using
  anolis-provider-sdk 0.3.0's checks. (#119)

### Changed

- **Startup checks the host before starting the I2C executor.** With a
  requirement unmet the executor is not started, every configured device is
  excluded with the reason, readiness carries the standard `host_check` /
  `host_unmet` keys, and provider health is `DEGRADED` with the reason instead
  of "i2c executor is not running". The startup log says
  `serving, not ready (...)` whenever no device is active.
- **Ownership is published as an opaque claim.** Each device carries
  `anolis.claim` = `i2c:<bus_path>:0x<aa>` (the SDK's canonical key) in place
  of the `hw.bus_path` / `hw.i2c_address` tags and the plain `bus_path` /
  `i2c_address` aliases. Requires an anolis runtime that checks claims; an
  older runtime skips these devices' ownership check.
  `docs/runtime-ownership-validation-inputs.md` describes the claim; ADR-0001
  carries a dated amendment.
- anolis-provider-sdk 0.2.0 -> 0.3.0. The SDK no longer sets the kernel's
  adapter-wide `I2C_TIMEOUT` / `I2C_RETRIES`, which ezo's `timeout_ms` used to
  set for every process on the bus. `hardware.timeout_ms` keeps its other use,
  the deadline for each queued bus job, and its schema title says so.
- CI conformance harness: anolis-protocol 1.6.0 -> 1.8.0, which adds the
  `--check-host` envelope check.

### Fixed

- Docs cited the capability conventions as executable profile §4; since
  anolis-protocol 1.7.0 they are §5. (#120)

## [0.3.5] - 2026-09-09

### Added

- **`hardware.sample_interval_ms`** (#114, default **2500**): how often this
  provider expects its samples to be refreshed. It has no sampling thread of its
  own — it samples when read — so this is the operator's statement of the
  consumer's poll interval, and should mirror the runtime's
  `polling.interval_ms`. Signal freshness bounds and `poll_hint_hz` derive from
  it. Optional, and the default matches `bioreactor-v1`, whose four runtime
  profiles all poll at 2500 ms — so the reference machine needs no change.

  It is not a no-op everywhere, though: a config polling *faster* than 2500 ms
  gets a bound sized for the default rather than its real cadence, which is loose
  rather than wrong (staleness is reported late, never early). The
  `mixed-bus-dev` Windows mock profiles poll at 500 ms and should declare
  `sample_interval_ms: 500` to get a tight bound.

### Fixed

- **Healthy probes reported STALE for most of every poll cycle** (#114).
  `stale_after_ms` was derived from `query_delay_us` — the delay between an EZO
  command write and its reply read, i.e. one transaction's latency — as though
  it were a sampling cadence. With the shipped `query_delay_us: 300000` that
  declared samples stale after 900 ms while the runtime refreshed them every
  2500 ms, so each sample was stale for ~1.6 s of every 2.5 s cycle,
  deterministically and forever. Measured on hardware: 886 `OK`<->`STALE`
  transitions across two probes in 8m38s, with `io_failed = 0`,
  `sample_failure_count = 0` and every read succeeding. Bread devices on the
  same serialized bus flapped zero times in the same window.

  The provider has no sampling thread — it samples on demand, when read — so it
  cannot observe its own refresh rate. Freshness now derives from a new
  `hardware.sample_interval_ms` (default **2500**, matching the shipped
  runtime's `polling.interval_ms`), which is the operator's statement of that
  cadence; `query_delay_us` keeps its real meaning and still bounds the I2C
  transaction and the cache-reuse window.

  Because the provider cannot verify the declared cadence, a mismatch is no
  longer silent: when the gap between two successful samples exceeds the derived
  bound, the provider warns **once per device** naming both numbers and the
  field to raise.

- **`poll_hint_hz` advertised an I2C latency as a poll rate** (#114, and the
  provider half of anolishq/anolis#269). It came from the same conflated
  constant, so the provider asked for 1000/300 = 3.33 Hz while actually being
  read at 0.4 Hz. It is now derived from `sample_interval_ms`.

### Changed

- The freshness derivation had been **duplicated** in `core/runtime_state.cpp`
  (which declares `SignalSpec.stale_after_ms` to the runtime) and
  `core/ezo_provider_runtime.cpp` (which makes this provider's own STALE
  verdict). Both copies are collapsed into one exported
  `runtime::stale_after_ms`, so there is a single definition of the rule. A test
  asserts the advertised and enforced bounds agree — it guards against the
  duplication being reintroduced, and passes against the old code too.

- The cadence-mismatch warning measures the gap on a **monotonic** clock and
  only between two *consecutive successful* reads. A Pi has no RTC, so NTP steps
  the wall clock forward shortly after boot; and the failure path deliberately
  leaves the sample stamps alone, so a gap spanning a run of failed reads would
  otherwise blame the cadence for a transport fault. Either would have latched
  the once-per-device warning on a false positive and permanently suppressed the
  real one.

- The provider warns at startup if `query_delay_us` implies a cache-reuse window
  that is not shorter than `sample_interval_ms`. A poll landing inside that
  window is served from cache rather than a fresh read, halving the effective
  rate — the same failure as #114 reached from the other side.

## [0.3.4] - 2026-08-01

### Added

- `--config-schema` (#110, executable profile v1 §2): prints the provider's
  config JSON Schema in the versioned envelope, emitted from the SDK v0.2.0
  declare-once toolkit. The SAME declaration now drives `--check-config`
  validation (all errors reported at once, with dotted paths) and typed value
  extraction — the advertised schema and the enforced validation cannot drift.
  Titles/defaults/placeholders carry the form-authoring knowledge the
  workbench previously hardcoded (anolis-workbench#270).

### Changed

- Config validation is schema-honest and STRICTER in corners the old
  hand-written parser let through (all shipped configs unaffected): quoted
  numerics (`timeout_ms: "300"`) and stoi trailing junk (`5abc`) are type
  errors; plain non-string scalars against string fields (`bus_path: 123`,
  `label: 5`, `id: 0x5`) are type errors; quoted decimal addresses (`"97"`)
  are rejected (strict `0xNN` string form); duplicated map keys are rejected
  outright; integer fields cap at int32 max explicitly. One loosening: plain
  octal addresses (`0o141`) now parse to their correct value instead of being
  misread as base-10 and rejected.

- Per-device STALE/FAULT health state (#87): `device_health` now derives a live
  device's runtime state — `STATE_FAULT` when the latest read failed,
  `STATE_STALE` when the cached sample is older than its freshness window, `OK`
  when fresh, `UNREACHABLE` when active but not yet sampled — via the SDK v0.1.5
  `DeviceHealthExtra.state` override, restoring the pre-migration nuance.
- Provider-level aggregate health metrics (#88 part 1): `provider_health` emits
  `configured/active/excluded_devices`, `call_success/failure_total`,
  `excluded_reason.<id>`, `bus_path`, and the `i2c_*` counters, and reports
  `DEGRADED` when the I2C executor is stopped, via the SDK v0.1.5
  `ProviderHealthExtra` hook.

### Changed

- Pin the provider SDK to v0.1.5 (from v0.1.4) for the health hooks above.

## [0.3.3] - 2026-07-22

### Changed

- Mock mode now runs through the bus (the follow-up noted in 0.3.2). A new
  `EzoCannedBus` answers the real EZO wire protocol below the transport
  (`?I,<code>,mock-1.0` identity, `?O,<tokens>` output config, a value CSV whose
  width matches the enabled outputs, control-command ACKs), so `mock://` now
  exercises the real EZO C-driver command + parse path instead of synthesizing
  samples above the bus. The above-bus mock synthesis (`fill_mock_identity` /
  `build_mock_sample` and the control-call short-circuit) is removed — mock and
  hardware now run the identical provider path, differing only in which
  `I2cBus` is built. Device settle timing is routed through `bus.delay_us`, so
  the canned bus is instant while real hardware still sleeps (behaviour
  unchanged). Mock read values are unchanged. (anolis-provider-sdk#19, #106)

### Added

- Always-on fault injection in mock: a fault spec on the `mock://` query
  (`mock://bus?read_fail_every=3&corrupt_every=5&…`) wraps the canned bus in the
  SDK `FaultInjectingI2cBus`, so tests drive real wire faults (NAK, timeout,
  short/corrupt reads, dropout, latency) over the real decode path. (#106)

## [0.3.2] - 2026-07-22

### Changed

- Migrated the real I2C transport onto the shared bus seam in
  `anolis-provider-sdk` 0.1.4 (`anolis::provider_sdk_i2c`), replacing the
  provider-local `ISession`/`LinuxSession` with the SDK's `I2cBus`/
  `LinuxI2cBus`. The duplicated `I2C_RDWR`/timeout/retry/errno mechanics and
  the per-address `IoStats` now live once in the SDK. This is a behaviour-
  preserving swap of the hardware read path — the `I2C_RDWR` construction,
  retry budget (`hardware.retry_count`), `EINTR`/`EAGAIN` handling,
  `I2C_TIMEOUT`/`I2C_RETRIES=0` open sequence, and io-counter accounting are
  unchanged — so the `io_ok`/`io_failed`/`io_retried_attempts` health keys
  behave exactly as in 0.3.1. Mock mode is unchanged: identity and samples are
  still synthesized above the bus (a `NoopI2cBus` stands in for the removed
  `NoopSession`). The through-bus, fault-injectable mock is a follow-up.
  (anolishq/anolis-provider-sdk#19)

## [0.3.1] - 2026-07-19

### Added

- Per-device transport io counters in `device_health()` (#100): `io_ok`,
  `io_failed`, `io_retried_attempts`, accumulated per address inside
  `LinuxSession` where the attempts happen. These measure **bus-level**
  health only — a transaction that completes electrically but carries a
  garbage or not-ready EZO payload counts as ok here and fails in the
  protocol-level `sample_*`/`call_*` counters. `io_retried_attempts` counts
  every attempt beyond an operation's first, so retry-masked bus trouble
  stays visible. Counters tally raw I2C transactions (one sample is several);
  the shared contract with other providers is the key vocabulary and the
  masked-retry property, not magnitudes. Mock builds report the keys at zero.

### Changed

- Kernel `I2C_RETRIES` is now set to 0 at session open: every attempt is
  performed and counted by the session's own retry loop, with
  `hardware.retry_count` as the single retry budget. The setting is
  adapter-global and persistent (i2c-dev writes `adapter->retries`), so
  writing 0 also clears any stale value a previous run left behind. On the
  Raspberry Pi target this is a structural no-op (i2c-core retries only on
  `-EAGAIN` arbitration loss, which the bcm2835 adapter never returns; its
  default is already 0). On adapters that do return `-EAGAIN`, total
  resilience is deliberately lower than the previous multiplicative
  kernel-times-userspace double retry — up to `(retry_count+1)^2` attempts
  before, exactly `retry_count+1` counted attempts now.

## [0.3.0] - 2026-07-04

### Added

- **Migrated onto `anolis-provider-sdk`.** The provider now builds on the shared
  SDK's `ProviderRuntime` + run-loop and device-model framework rather than a
  private copy, pinned to SDK v0.1.2. (#85, #86, #89)
- **Per-device health metrics + `last_seen`** — health enrichment surfaced per
  device (SDK#9). (#86)
- **Restored ezo `WaitReady` diagnostics** (init/readiness reporting; Part 2 of
  #88). (#91)
- Curated default signal set. (#56)

### Changed

- Device-model refactors toward the SDK: `EzoDeviceType` moved into the devices
  layer; read/call delegated to wrapped-result execution functions; single-stage
  error mapping on the call path; signal-quality rule extracted into
  `devices::quality_from`; C++20 `std::format` adopted for diagnostics.

### Fixed

- `min_timestamp` is treated as a non-fatal freshness hint rather than a hard
  error (ezo#70 Stage 4). (#76)
- Capabilities: `signal_ids` are snake_case and per-type `function_ids` are
  numbered from 1. (#61)

### CI

- Native arm64 unit-test lane; clang-tidy diff gate promoted to blocking;
  pinned clang-format / clang-tools; routine dependency maintenance.

## [0.2.7] - 2026-06-22

### Added

- **ADPP conformance level 2.** Declare `conformance_level = 2` in
  `config/conformance.toml`. The provider satisfies the L2 clauses of the ADPP
  semantics: a non-Hello request received before a successful Hello is rejected
  with `CODE_FAILED_PRECONDITION` (§3.2), and `function_id` is preferred over
  `function_name` when both are supplied in a `Call` (§6.2).

### CI

- Add the ADPP `provider.conformance` lane: run the pinned
  `anolis-adpp-conformance` harness against the built binary using the
  provider-owned `config/conformance.toml` manifest.
- Add a ThreadSanitizer lane and the shared Valgrind leak-check hardening
  workflow.
- Add a keyless dependency/CVE scan (`cve-bin-tool`) lane.

### Changed

- Routine dependency maintenance: refresh pinned GitHub Actions to the current
  org-tracked revisions.

## [0.2.6] - 2026-06-16

### Changed

- Bump the vcpkg baseline to the vcpkg `2026.06.01` release: protobuf
  `5.29.5` → `6.33.4`, with abseil and the rest of the C++ dependency set
  refreshed. No source changes required.
- Centralize the vcpkg pin: the shared `setup-vcpkg` action now derives the
  vcpkg commit from `vcpkg-configuration.json`, so the per-workflow
  `VCPKG_COMMIT` env was removed.

### CI

- Migrate Windows build to Visual Studio 2026. The hosted `windows-2025` /
  `windows-latest` runner image moved from VS 2022 to VS 2026; update the
  `base-windows-msvc` preset generator `Visual Studio 17 2022` →
  `Visual Studio 18 2026` and move the Windows CI lane from `windows-2022` to
  `windows-2025`. The plain `x64-windows` triplet inherits the image's default
  toolset (`v145`), so no triplet/toolset changes are required.
- Add CI OK aggregator gate: removed `paths-ignore`, added `dorny/paths-filter`
  to detect code-vs-docs changes, gated all jobs behind the filter, and added a
  final `ok` job as the sole required status check for `main` branch protection.

## [0.2.4] - 2026-04-24

### Changed

- Updated `anolis-protocol` dependency from v1.1.4 to v1.2.0. The new release
  adds `optional` presence to `ArgSpec` bounds fields. No source changes
  required in this provider.

## [0.2.3] - 2026-04-23

### CI

- Fixed binary portability: added custom `triplets/x64-linux-static.cmake` vcpkg triplet
  (`VCPKG_LIBRARY_LINKAGE=static`, `VCPKG_CRT_LINKAGE=dynamic`, `VCPKG_CMAKE_SYSTEM_NAME=Linux`)
  and applied it to the `ci-linux-release` configure preset via `VCPKG_OVERLAY_TRIPLETS`.
  All vcpkg dependencies (protobuf, yaml-cpp, gtest) are now statically linked into the
  released binary. glibc remains dynamic. The tarball contains a single self-contained executable.
  ezo-driver (`ezo_core`) was already explicitly static and is unaffected by the triplet change.

## [0.2.2] - 2026-04-23

### Changed

- Validation Assets paths updated to use `anolis-projects` layout.
- Bump `anolis-protocol` FetchContent pin from `v1.1.3` to `v1.1.4`.

### CI

- Version-sync check wired: `version-locations.txt` added tracking `CMakeLists.txt`
  and `vcpkg.json`; CI calls reusable `version-sync` workflow from `anolishq/.github`.
- `vcpkg.json` version aligned to `0.2.0` (was stale at `0.1.0`).
- `.anpkg` added to `.gitignore`.

### Docs

- Build setup and Validation Asset references updated.

## [0.2.1] - 2026-04-21

### CI

- Add `ci-linux-release` CMake preset with `EZO_DRIVER_DIR`; release workflow
  updated to use it.

> **Note:** the `v0.2.1` tag was applied to a CI-only commit; version strings in
> source remained at `0.2.0`. This entry is recorded for completeness.

## [0.2.0] - 2026-04-21

### Changed

- Switch `anolis-protocol` dependency from git submodule to FetchContent, pinned at `v1.0.0` then bumped to `v1.1.3`.
- Cut `ezo-driver` dependency to `find_package`; located via `EZO_DRIVER_DIR` CMake variable — removes the submodule requirement.
- Remove stale `ANOLIS_PROTOCOL_DIR` variable from `CMakePresets.json`.

### CI

- Pin org reusable workflow refs from `@main` to `@v1`.
- Add metrics collection to release workflow; `metrics.json` uploaded as release asset on each `v*` tag.

## [0.1.0] - 2026-04-20

First tagged release. The EZO provider was developed in full before tagging; this
entry summarizes the meaningful work that landed prior to `v0.1.0`.

Historical note: this changelog was written retrospectively from git history at the
time of the first tagged release. Earlier development was tracked in commit messages
only.

### Added

- Full ADPP v1 device provider implementation over gRPC: `Handshake`, `Health`,
  `ListDevices`, `DescribeDevice`, `ReadDevice`, `CallDevice`, `StreamTelemetry`.
- I2C executor/session core bridging `ezo-driver` into the ADPP surface: runtime
  wiring, health metrics, and unit tests.
- EZO pH vertical slice: startup identity checks, active/excluded inventory,
  cached sampling, and ADPP `ListDevices`/`DescribeDevice`/`ReadDevice` handlers.
- Full EZO family coverage (DO, ORP, EC, RTD, …): generalized sampling/read paths
  with per-sensor multi-output signal surfaces.
- Safe EZO call dispatch (`find`, `set_led`, `sleep`) with strict validation,
  executor dispatch, and call-aware health telemetry.
- Mixed-bus (CRUMBS + EZO) validation configs, runbooks, and evidence templates for
  combined bread+ezo hardware sessions.
- `dev-linux-hardware-*` preset aliases aligning Linux hardware preset naming with
  `anolis-provider-bread`.
- Cross-platform CI: Linux build/test lane and Windows build lane via shared org
  workflows.
- Release workflow: on `v*` tag, builds `dev-release` preset, packages binary +
  source tarball + `manifest.json` + `SHA256SUMS`.

### Changed

- Mixed-bus validation assets simplified to two canonical baseline flows (Windows
  mock, Linux real-hardware); legacy conflict-focused assets removed.
- Operator commands consolidated into `config/mixed-bus/COMMANDS.md`.
- Linux mixed-bus baseline provider configs aligned to active CRUMBS lab hardware
  map (`0x0A`, `0x14`, `0x15`, `0x63`, `0x61`).
- `docs/` flattened into canonical top-level documents; nested directory structure
  removed.
- Protocol submodule URL migrated from `FEASTorg/anolis` to
  `anolishq/anolis-protocol` after protocol extraction.
- EZO timeout increased to match slow hardware handshake.
- Default polling interval updated based on hardware feedback.
- CI dependency checkout pinned to immutable release tag: `ezo-driver` `v0.5.1`.
- Org renamed from `FEASTorg` to `anolishq` throughout.
- License: AGPL-3.0.

### Removed

- Hardware configs moved to `anolis` main repo; no longer tracked here.

[Unreleased]: https://github.com/anolishq/anolis-provider-ezo/compare/v0.3.3...HEAD
[0.3.3]: https://github.com/anolishq/anolis-provider-ezo/compare/v0.3.2...v0.3.3
[0.3.2]: https://github.com/anolishq/anolis-provider-ezo/compare/v0.3.1...v0.3.2
[0.3.1]: https://github.com/anolishq/anolis-provider-ezo/compare/v0.3.0...v0.3.1
[0.3.0]: https://github.com/anolishq/anolis-provider-ezo/compare/v0.2.7...v0.3.0
[0.2.7]: https://github.com/anolishq/anolis-provider-ezo/compare/v0.2.6...v0.2.7
[0.2.6]: https://github.com/anolishq/anolis-provider-ezo/compare/v0.2.4...v0.2.6
[0.2.4]: https://github.com/anolishq/anolis-provider-ezo/compare/v0.2.3...v0.2.4
[0.2.3]: https://github.com/anolishq/anolis-provider-ezo/compare/v0.2.2...v0.2.3
[0.2.2]: https://github.com/anolishq/anolis-provider-ezo/compare/v0.2.1...v0.2.2
[0.2.1]: https://github.com/anolishq/anolis-provider-ezo/compare/v0.2.0...v0.2.1
[0.2.0]: https://github.com/anolishq/anolis-provider-ezo/compare/v0.1.0...v0.2.0
[0.1.0]: https://github.com/anolishq/anolis-provider-ezo/releases/tag/v0.1.0
