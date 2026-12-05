# Event Market Execution Engine

This C++20 project records price updates from Kalshi, a prediction market, and
lets you play them back in order. When the prices of two related contracts
suggest a trade, how quickly can that opportunity disappear?

Take two contracts that depend on the same closing price of Bitcoin. If Bitcoin
finishes above $100,000, it also finishes above $99,000. Sometimes the quoted
prices make buying a combination of contracts look worthwhile. There might
only be a few contracts available at one price, and the other price could
change before the second order arrives. The engine reads live prices and lets
you simulate those orders at different delays when you replay the recording.

## Try the demo

Replay a small sample on your machine with a C++20 compiler and CMake. No
Kalshi account is needed. You'll see an opportunity appear, change, and
disappear as the available quantity changes. [Run the replay demo](docs/guides/OFFLINE_STUDY.md#run-the-replay-demo).

## Performance

In a local benchmark on an Apple M2 Pro, the median time to process a price
update fell from **3.92 to 2.58 microseconds** after the engine stopped parsing
each message twice and copying its contents. This measures the work from
reading a message in memory to updating the order book. [Benchmark setup and results](docs/engineering/PERFORMANCE.md#read-only-controller-decode-path-2026-09-15).

## What we're testing now

The next study will replay a fresh 30-minute recording with five simulated
order delays. We'll track how often a trade completes and what happens when
only part of it goes through. [Study plan and current status](docs/project/IMPLEMENTATION_PLAN.md#prospective-chronological-study).

For a closer look at the C++ implementation, start with the
[architecture guide](docs/engineering/ARCHITECTURE.md). The [documentation index](docs/README.md)
also covers data capture, benchmarks, and building from source.
