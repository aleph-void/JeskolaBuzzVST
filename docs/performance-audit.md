# BuzzBridge performance audit and implementation plan

Audited on Windows on 2026-12-25 against `dc16910` and the repository's pinned VST3 SDK `3cdf9ca`. The audit covered both processors, the Win32 direct loader, the x64 to Win32 bridge, resampling, automation, MIDI and control operations that can interrupt playback.

**Follow-up status.** Task A now limits the callback's wait for an unresponsive helper. See [bridge recovery](#bridge-recovery) for the implementation and remaining limitations. The paired results below predate that change. Tasks B and C can start independently.

## Measurements

At 48 kHz a 64-frame callback has 1,333 µs for the **entire** audio graph. In the final series the x64 fixture with four note events fell from **1,106.0 to 294.2 µs at p99**, about 73% lower. The original build exceeded that budget 12 times. The final build stayed within it in this run. An earlier series still saw overruns, so keep bridge stalls at the top of the plan.

These are wall-clock microseconds inside `BuzzProcessor::process`. Each cell shows the baseline followed by the updated build. The p50 and p99 columns give the median of five run-level percentiles. Max is the worst single callback. The last column totals callbacks exceeding the full buffer duration out of 20,480 per build and row.

| Path | Frames | Events | p50 µs | p99 µs | Max µs | Over budget |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Win32 direct | 64 | 0 | 18.3 → 1.6 | 110.1 → 2.4 | 309.9 → 228.1 | 0 → 0 |
| Win32 direct | 64 | 4 | 2.4 → 1.9 | 4.1 → 3.1 | 122.3 → 229.8 | 0 → 0 |
| Win32 direct | 512 | 0 | 17.0 → 9.1 | 28.8 → 16.3 | 814.9 → 235.8 | 0 → 0 |
| Win32 direct | 512 | 4 | 19.2 → 11.0 | 33.5 → 16.2 | 1,132.8 → 228.1 | 0 → 0 |
| x64 bridge | 64 | 0 | 62.3 → 35.4 | 250.9 → 74.2 | 627.3 → 516.7 | 0 → 0 |
| x64 bridge | 64 | 4 | 798.9 → 182.4 | 1,106.0 → 294.2 | 1,574.6 → 695.8 | 12 → 0 |
| x64 bridge | 512 | 0 | 253.6 → 37.9 | 1,580.9 → 102.3 | 1,975.3 → 384.9 | 0 → 0 |
| x64 bridge | 512 | 4 | 667.1 → 173.8 | 983.1 → 313.5 | 2,475.2 → 2,196.8 | 0 → 0 |

[Per-run measurements](performance-measurements.csv) include the alternating run order. The machine was an Intel Core Ultra 9 185H running Windows build 26300, MSVC 19.52, Release. Each pass warmed up for 256 callbacks and timed 4,096 per case at 120.75 BPM. Four events means two note-on/off pairs at distinct offsets. Zero events still includes periodic ticks. The baseline used the original production sources with the same benchmark loop and fixture DLL. Each x64 client ran its matching helper.

The table uses the `final` series. The CSV also includes a `pre_review` series from before the restore and reactivation fixes. That series measured 707.6 → 163.7 µs at p99 for the same x64 64-frame MIDI case, with 10 → 2 overruns and a patched maximum of 1,687.2 µs. Scheduling and power state were uncontrolled. Even the unchanged baseline varied considerably between series. Compare within each series. In the final series the direct 64-frame MIDI maximum rose despite a lower p99.

The fixture is a mono generator with a pulse followed by silence or a held level. It particularly benefits from shared channel conversion and flushing subnormal filter tails. Timing changes also alter the audio produced by the buggy baseline. These numbers measure the combined patch on this workload. They cannot isolate the cost of each fix or predict a DAW session.

### Verification

- **Windows** — Both Release plugins and the Win32 helper built. CTest passed the Win32 and x64 processor suites with 20 and 22 registered cases, including tests through the real helper. The Win32 loader runner reported 635 cases with zero failures, including 12 explicit skips covering full Gear scans and a known hanging machine test. The benchmark ran separately. The local SDK checkout was at a different revision, so the builds used an isolated copy of the pinned SDK.
- **Wine 10.0** — On Ubuntu 26.10 under WSL, the repository's llvm-mingw 20250709 toolchain cross-built the 32-bit plugin and test runners. With the MSVC fixture DLL and bundled Gear, the direct processor suite reported 20 cases with zero failures. The loader runner reported 634 cases with zero failures, including 13 explicit skips. The extra skip was `MachineLoader.LoadBTDSysPulsar`, whose DLL requires MFC42.
- **Compatibility exception** — In a separate experiment, making Windows' native `mfc42.dll` available to that machine under Wine caused `LoadBTDSysPulsar` to crash on both `dc16910` and the patched build. The normal Wine run passed again after removing the temporary link. The Windows loader test passed. Keep this case isolated in task E.

No DAW, yabridge session or full machine sweep was run. Only the Windows benchmarks above used paired before/after measurements.

## Confirmed findings and changes in this patch

| Finding | Change | Regression evidence |
| --- | --- | --- |
| Integer tick lengths accumulated error. At 120 BPM and four ticks per beat the correct period at 44.1 kHz is 5,512.5 samples. Repeating 5,512 loses 240 samples per minute. Fractional BPM changes could also hit the integer cache. | `BuzzProcessor::updateMasterInfo` requests host tempo, preserves the last usable value across missing context, rescales the remaining beat fraction and carries fractional samples across ticks. Both architectures use the same countdown. | `FractionalTicksStayOnGrid` checks 524,288 machine samples at 120.75 BPM. `TempoChangePreservesPhaseAcrossMissingContext` changes tempo within one integer BPM. |
| A forced MIDI tick restarted the clock. Win32 reset `PosInTick` after calling the machine, and skipped track-only writes when `GlobalVals` was null. A coincident release could disappear. | `dispatchTick` resets position before calling the machine, writes track slots independently and leaves the next tempo boundary intact. MIDI callbacks receive all releases. The single Buzz note slot holds a coincident gate for one machine sample. | `NotesDoNotRestartTempoClock`, `CoincidentReleaseReachesBothGates` and `AudioPositionAdvancesAndResets`. |
| Scaling MIDI by each block's rounded length moved events across different partitions of the same audio. The resampler simulated the entire block just to count samples. | `BuzzResampler::inputSamplesRequired` uses the exact starting phase and the length of the output prefix. Prediction is constant time. Re-activation clears converter history. | `ResampledNotesIndependentOfBlockSize` compares 2,048, 31 and single-frame blocks. `ResamplerPredictsExactConsumption` includes a fractional host rate. |
| The final automation point was applied at the start of the block. Bypass could filter or delay dry input and leave a second output unwritten. | The processor consumes due points at Buzz ticks, splits rendering at bypass changes and selects dry audio at host offsets. Mono dry input feeds both outputs, including in-place processing. | `AutomationWaitsForItsOffset`, `BypassUsesEveryPointAndAcceptsZeroFrameFlush`, `InPlaceMonoBypassIsDryAtHostOffsets`. |
| A state restore discarded the whole first block of automation. Reactivating the x64 bridge could also replay the previous note. | Saved values win over controller defaults at offset zero. Later points still run, including resampled bypass. The bridge resends unchanged parameters on reactivation only if they have the Buzz state flag. | `RestoreKeepsLaterAutomationInFirstBlock` failed on both builds before the fix. `ReactivationDoesNotRetriggerLastNote` failed on x64. |
| Every note, tick and small render waited for a separate pipe reply. The host still started an unused polling thread. Failed renders could report success with the previous buffer. | `BridgeClient` groups ordered commands through the next Work, drains all replies and flushes at block end. The helper runs one command loop. Generator transfers can span 4,096 frames. The child keeps individual machine calls at 256 or fewer. Failed Work clears `hasOutput` and returns an error. | `BatchedCommandsDrainAllReplies` exercises failure, 130 MIDI commands, an oversized tick and a trailing release. `FailedWorkCannotReplayPreviousAudio` checks stale state and a subsequent ping. |
| Control changes could unload a Win32 machine while rendering. The x64 busy path discarded releases. Restoring additional tracks left empty rows and skipped bridge track setup. | Both modes now use a non-waiting audio-side lock and remember releases during contention. State serialization copies a snapshot before host writes. UI and state restoration use `setTrackCount`. | `BusyControlThreadCannotSwallowRelease` and `RestoredTrackIsAppliedOnFirstTick`. |

The original binaries failed the first four machine timing probes in both modes and the stale-output probe on x64. The remaining tests cover additional cases added during implementation. The test DLL reports tick length and both note gates through audio samples so the same assertions exercise the real loader and IPC.

Additional changes remove render-path diagnostics and peak scans, reserve common event, tick and resampling storage, skip sorting ordered MIDI, and flush subnormal filter tails locally on SSE2. Identical stereo output shares one conversion until the channels diverge. The continuity tests include a mono prefix, a stereo passage and a return to mono. Bridge startup now waits briefly on the child with backoff and confirms readiness before opening shared memory.

### Compatibility constraints

- Keep the saved-state format, VST IDs, Buzz parameter packing, machine fault guards and oversized work buffers. The bridge command IDs and record sizes are unchanged. The tick sentinel's value carries the scheduled sample count. A zero value retains legacy behavior. Deploy the matching helper to pick up all fixes.
- Keep MIDI, Tick and Work ordered on one machine thread. The existing command batch fits 64 commands or 4,096 bytes. Larger snapshots use separate transfers under the same deadline. Effects still split at 256 frames so a false Work can pass through only its own input.
- Keep the distinction between host frames and 44.1 kHz machine samples. Parameter values are stepped at Buzz ticks. Bypass operates at host offsets. The clock runs relative to activation and uses four ticks per beat. Absolute song alignment remains open in task D.
- The processor accepts finite host rates from 1,000 to 1,000,000 Hz. Conversion rounds rates to whole microhertz to keep the count predictor and the renderer on the same sample boundaries.

## Implementation plan for follow-up agents

Each task below is a separate change with its own evidence and completion checks. Keep the benchmark optional. Use deterministic assertions in CI and report distributions from the same machine for performance decisions.

### Bridge recovery

Task A is implemented for the Windows x64 bridge. The direct Win32 plugin runs third-party code in the calling process and has no helper to isolate.

- The callback still waits for current-block audio. The pipe client uses overlapped I/O with one deadline measured from callback entry. The budget is 75% of the buffer duration, clamped to 1–20 ms. The lower limit allows scheduling for very short blocks. It can exceed the duration of those blocks. Timer precision, OS scheduling and other work in the graph can still cause overruns. There is no additional block of plugin latency.
- All writes, reads, oversized ticks and trailing commands share that budget. A failure hides shared audio immediately. Generators return silence and effects return dry host input for the whole block, including in-place or resampled audio. Callbacks during recovery take the same fallback and skip incoming events and automation. Offline rendering and control operations have a separate 10-second wait per pending I/O.
- A Windows thread pool worker can spend up to 50 ms draining a known number of late reply bytes and stopping the machine. It never renders the delayed audio. A broken pipe, incomplete write or failed drain forces teardown. Outstanding I/O uses client-owned storage until cancellation completes. The replacement gets a unique pipe and mapping, the selected DLL, tempo, track count and wave files. The first tick resends stateful parameters. Notes, private DSP state and transport phase can be lost.
- A second forced restart before one second of healthy audio, or unsuccessful restoration, leaves the instance in fallback until reloaded. This prevents repeated launches of a machine that always hangs. Shutdown interrupts control waits and joins the recovery work outside the machine lock.

Run the x64 integration suite with the matching Win32 helper and timing fixture. The tests exercise stalled Work, child exit, dry fallback, late reply isolation, queue capacity, oversized ticks, trailing MIDI, offline processing and shutdown. CTest has a 90-second outer timeout. The optional benchmark reports fallback callbacks separately and measures 4,096 successful calls per case.

In five Windows x64 Release runs with 256 frames at 44.1 kHz, a fixture that slept for 1,500 ms in Work returned control to the host in 4.54–4.81 ms of a 5.80 ms buffer. An abrupt child exit returned control in 1.61–2.33 ms. Each run verified automatic recovery, second-track routing and subsequent playback. The original bridge failed the stall test's 250 ms safety check.

The separate 48 kHz benchmark recorded no fallbacks or full-buffer overruns in 81,920 measured callbacks across the four x64 cases. The median run-level p99 for 64 frames with four MIDI events was 131.0 µs. These five runs are a follow-up smoke test under different system load. They do not establish a speedup over the earlier paired series or guarantee a DAW deadline.

#### Original task A acceptance criteria

**Owner** — Windows IPC. Start in `src/bridge/BridgeClient.{h,cpp}`, `BridgeIPC.h`, `BuzzBridgeHost32.cpp` and `tests/test_MachineTiming.cpp`. Coordinate the processor fallback with B.

1. Add a test-only fixture mode that pauses a Work, exits during a batch, or delays the final response. Run each failure test under an external timeout. Record callback duration and subsequent session health.
2. Give the transport an explicit in-flight state, a session generation and a deadline for the entire realtime block. Cover writes, reads, capacity flushes and oversized tick fallback. Keep cancellation, waiting for the child and relaunch on a non-audio thread. Keep buffers alive until cancelled I/O completes.
3. Quarantine a timed-out session. Return generator silence or dry effect input and ignore late replies. Restore tracks, state and wave references on a fresh session before publishing it. Keep offline renders separate from realtime deadlines.
4. Preserve the current zero-added-block behavior unless a pipelined design is explicitly selected. If adding latency, report it through VST3 and align bypass and events with task D.

**Done when** a deliberately stalled or killed helper cannot hold the callback until the child recovers, late replies never become new audio, recovery needs no DAW restart and healthy p99 stays within the measured run-to-run range. Include a shutdown test with an unresponsive child.

### B · P1 · Shorten control operations during playback

**Owner** — Processor and controller lifecycle. Inspect `BuzzProcessor::notify`, `loadBuzzMachine`, `setState`, `getState` and `sendMachineLoadedToController`. Start with instrumentation independently of A. Agree on session ownership before changing IPC.

1. Count failed audio lock attempts, dropped frames and skipped automation with per-instance counters read off the audio thread. Exercise a track resize, WAV replacement, project save and a machine with many value descriptions while rendering sustained notes.
2. Move file decoding, metadata formatting and controller messages outside the render lock. Cache or batch the per-value `DescribeValue` requests. Prepare new machine state separately where the DLL supports it. Publish only at a safe boundary and retire the old state off the audio thread.
3. Define the behavior for skipped notes, parameter changes and elapsed time during an edit. The current fallback mutes a contended block, remembers key releases and pauses the render clock. Preserve the existing stopped-host load response and retry path.

**Done when** metadata reads and saves add no silent blocks in the sustained-note test, edits cannot invalidate buffers in use, and a failed load still produces one terminal response without requiring `process()`.

### C · P1 · Measure and remove residual callback allocations

**Owner** — Realtime buffers and tests. Start in `BuzzProcessor::collectMidiEvents`, `processParameterChanges`, `updateResamplers`, `BuzzResampler::processBuffered` and `HandleTick`. Develop a standalone allocation probe first to avoid overlapping B.

1. Count wrapper allocations separately in the plugin and child. Include the first callback after setup, sorted and shuffled events, a dense chord with over 256 events, many automation queues, changing block lengths and 22.05–192 kHz. Keep the probe outside normal release builds.
2. Profile capacity misses before changing storage. The processor currently reserves 256 MIDI entries and the exposed parameter count. Larger lists can grow vectors. Oversized blocks can grow conversion buffers. Effect input still copies through a vector and moves its unused tail.
3. Stream sorted events or use reusable ordered storage with a tested overflow policy. Preserve tie order and every release. Compare a small carry buffer with the current effect input path before replacing it. Keep zero-machine-sample blocks and exact prefix prediction.

**Done when** the declared workload has zero wrapper heap operations in callbacks, dense MIDI keeps release ordering, and output agrees within `1e-6` across single-frame, irregular and large blocks. Publish the limits and any out-of-range behavior.

### D · P1 · Establish transport alignment and measured plugin latency

**Owner** — Musical timing and DSP. Start with independent probes in `tests/test_ProcessorRegression.cpp` and `tests/TimingMachine.cpp`. Coordinate processor edits with B and any new bridge fields with A.

1. Test start at a nonzero beat, forward/backward seeks, loop wrap, stopped preview, missing context and tempo ramps. `BuzzCallbacks::GetSongPosition` and `GetStateFlags` currently return constants. The advancing frame counter describes machine work since reset.
2. Request only the additional VST context fields used. Define how to distinguish a seek from an uninterrupted timeline and how to fall back without valid position data. Derive beat phase once for both architectures. Avoid duplicate forced ticks at exact boundaries.
3. Render impulses through a transparent effect and generator at 44.1, 48, 96 and 192 kHz. Measure converter delay and probe optional machine latency before changing the inherited VST latency report. Track filter phase separately from compensable fixed delay. Test wet/dry transitions in a DAW.

**Done when** direct and bridge renders agree on the first post-seek tick within one machine sample, continuous playback keeps the existing drift bound, and documented delay matches measured host compensation for supported paths.

### E · P2 · Expand the workload and isolate slow gear discovery

**Owner** — Compatibility and profiling. Can run independently. Use `tests/test_AllMachines.cpp`, `src/vst3/SharedGearScan.h`, `GearScanner.cpp` and `BuzzController::startBackgroundScan`.

1. Extend the generator benchmark to mono, stereo and MDK effects, dense automation, long silence after an impulse, and 1, 8 and 32 instances. Include WINE/yabridge and a Windows DAW. Report p50, p99, maximum, overruns, allocations and machine calls per rendered second.
2. Compare the direct stereo effect's two sequential Work calls with the helper's MDK and mono paths using a stateful left/right impulse fixture. Establish the machine's actual channel contract before altering routing.
3. Measure cold and cached gear scans, directory changes and closing the editor during a slow scan. The shared scan timeout applies to waiters while the controller still joins its worker. If loading DLLs dominates or stalls shutdown, prototype isolated probing with a timeout and cache invalidation by path and file version.

**Done when** results identify the workload and machine behind each slow case, scans do not block editor shutdown on a stuck probe, and compatibility reports show any routing differences.

## Reproduction

Use a recursive checkout with the pinned SDK and an MSVC developer shell. These commands use the CI generator. For Visual Studio 2026 substitute `Visual Studio 18 2026`. Point the x64 tests at the matching Win32 Release directory. Omitting that option still runs processor-only tests.

```powershell
cmake -S . -B build32 -G "Visual Studio 17 2022" -A Win32
cmake --build build32 --config Release --target BuzzBridge BuzzBridgeHost32 BuzzBridgeTests BuzzProcessorTests
ctest --test-dir build32 -C Release --output-on-failure --timeout 120
cmake -S . -B build64 -G "Visual Studio 17 2022" -A x64 -DBUZZ_TEST_BRIDGE_DIR=build32/bin/Release
cmake --build build64 --config Release --target BuzzBridge BuzzProcessorTests
ctest --test-dir build64 -C Release --output-on-failure --timeout 120
$env:BUZZ_BENCHMARK = "1"
try {
    & .\build32\bin\Release\BuzzProcessorTests.exe
    & .\build64\bin\Release\BuzzProcessorTests.exe
} finally {
    Remove-Item Env:BUZZ_BENCHMARK
}
```

The Win32 processor target builds the fixture DLL alongside the test executable. The x64 integration target uses that DLL and the real child process. Both paths use the same event schedule. To compare a future revision, use separate build trees, pair each client with its own helper, alternate the run order and archive the per-run output along with compiler, CPU and power settings.

### Wine direct-mode verification

Use a separate recursive Linux checkout with LF endings and an initialized 64-bit Wine prefix with 32-bit support. The build script patches an SDK header for MinGW and recreates its build and staging directories. Copy the Win32 MSVC fixture into `$WINEPREFIX/drive_c/fixture/BuzzTimingMachine.dll`. For the optional loader tests, extract the DLLs in `data/mdb_machines.zip` under Wine's `%USERPROFILE%\Buzz\Gear`, treating backslashes as directory separators.

```bash
bash scripts/build-linux-wine.sh
export LLVM_MINGW_ROOT="${LLVM_MINGW_ROOT:-$PWD/third_party/llvm-mingw/llvm-mingw-20250709-ucrt-ubuntu-22.04-x86_64}"
cmake -S . -B build-wine -DBUZZ_TEST_BRIDGE_DIR:STRING=C:/fixture
cmake --build build-wine --target BuzzProcessorTests BuzzBridgeTests
timeout 100 wine build-wine/bin/BuzzProcessorTests.exe
timeout 100 wine build-wine/bin/BuzzBridgeTests.exe
```

The `:STRING` override keeps CMake on Linux from treating the Windows drive letter as a relative Linux path. Without the MSVC fixture, omit the reconfiguration step to run the eight processor-only cases.
