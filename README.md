# Event Market Execution Engine

A C++20 engine that captures Kalshi market data, maintains sequence-aware order
books, and deterministically replays market state and candidate decisions. It
also simulates execution with explicit fees, depth, and funding assumptions.

[Run the demo](#replay-a-synthetic-session) · [See the benchmark](#performance) ·
[Read the architecture](docs/engineering/ARCHITECTURE.md)

```mermaid
flowchart LR
    F[Kalshi frames] --> J[Checksummed journal]
    F --> D[Decode and normalize]
    J -->|Replay| D
    D --> B[Sequence-aware order books]
    B --> C[Incremental candidates]
```

A sequence gap makes the affected book non-actionable until a fresh snapshot
restores it. Live and replayed messages use the same decoder, normalizer, and
market-state processor. The venue-neutral core uses fixed-point arithmetic and
updates only the candidates that depend on the changed book.

## Replay a synthetic session

Run from the repository root with CMake 3.25+ and a C++20 compiler. The first
configure downloads the pinned JSON dependency. The demo uses local synthetic
data and needs no Kalshi credentials.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DEME_BUILD_BENCHMARKS=ON
cmake --build build --config Release --target event-engine eme_study_tests

./build/eme_study_tests --fixture build/replay-demo
./build/event-engine session replay build/replay-demo/session-0 build/replay-demo/session-0/replay.json
```

With a multi-config generator such as Visual Studio, use `build/Release/` for
the executables. On Windows the executables have the `.exe` suffix. The fixture
writer requires a new output directory, so choose a new name to generate it
again. You can replay an existing fixture repeatedly.

The fixture has two markets, two snapshots, and two deltas that remove quoted
depth. The CLI emits JSON Lines showing one candidate opening, updating, and
becoming invalid. The final `replay_complete` record reports four market records
and three candidate events. The [offline study guide](docs/guides/OFFLINE_STUDY.md)
uses the same fixture to show how fees and simulated execution delay affect the
result.

## Performance

Reusing the parsed JSON and removing a raw-record copy cut the median local
processing time per update by **34%** in the controller benchmark.

| Controller | p50 per update | p99 per update |
| --- | ---: | ---: |
| Original | 3.916 µs | 8.209 µs |
| Shared parsed input | 2.583 µs | 4.563 µs |

The [before/after measurement](docs/engineering/PERFORMANCE.md#read-only-controller-decode-path-2026-09-15)
used 10,000 synthetic deltas per run on an Apple M2 Pro with AppleClang 21 in
Release. It covers subscription routing, decoding, normalization, and book
updates. Network I/O, journal writes, and candidate evaluation are outside the
timed path.

To measure the current controller with the same workload shape, build and run
the feed benchmark after configuring as above.

```sh
cmake --build build --config Release --target eme_feed_benchmarks
./build/eme_feed_benchmarks
```

The benchmark alternates the current per-market and shared-subscription
protocols. Its CSV reports p50 and p99 for each run, and the executable checks
final book quantity and sequence.

### Paced replay

Run the same journal with evenly spaced arrivals and with bursts of 32 updates
at the same average rate. Each run checks that its replay output is identical
to the unpaced baseline and reports p50, p99, and peak waiting updates.

```sh
cmake --build build --config Release --target eme_paced_replay_benchmark
./build/eme_paced_replay_benchmark > build/paced-replay.csv
```

See the [workload, metric definitions, and results](docs/engineering/PERFORMANCE.md#paced-replay-under-bursts).

## Current capabilities

- **Capture and replay.** The optional [read-only collector](docs/guides/READONLY_CAPTURE.md)
  records market data over TLS/WebSocket with bounded background persistence.
  Finalized [sessions](docs/formats/SESSION_FORMAT.md) bind metadata and journal
  bytes with SHA-256 fingerprints and a verified record count.
- **Market relationships.** Reviewed [metadata snapshots](docs/formats/METADATA_FORMAT.md)
  assign stable market IDs and compile relationships into payoff templates. The
  engine tracks [gross candidates](docs/engineering/CANDIDATES.md) and can
  [size two-leg portfolios](docs/engineering/NET_SIZING.md) after fees and funding.
- **Execution studies.** [Offline simulation](docs/guides/LIFECYCLE_STUDY.md),
  [live paper simulation](docs/guides/LIVE_PAPER.md), and conditional basket
  observation use explicit assumptions for depth, fees, or fills. Connectivity
  is read-only and the economic results are simulated.

The [implementation plan](docs/project/IMPLEMENTATION_PLAN.md#current-decision--2026-09-24-after-prospective-passive-capture)
tracks the next validation steps. The [documentation index](docs/README.md)
links to the CLI workflows, file formats, research, and contributing guide.

## Tests and core-only build

```sh
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

For a network-independent core-only build, configure a separate directory with
`-DEME_BUILD_KALSHI_GATEWAY=OFF -DEME_BUILD_CLI=OFF`.
