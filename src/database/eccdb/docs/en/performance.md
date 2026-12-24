# EccDB and OpenDB on a ten-million-instance routed design

[Architecture](index.md) · [C++ integration](guide.md) · [API reference](api.md) · [Testing](testing.md) · **Performance** · [简体中文](../zh-CN/performance.md)

On this synthetic design with 10.79 million instances, **archive readback took 45.75 s in EccDB and 109.54 s in OpenDB. EccDB used 15.34 GiB more resident memory after readback.**

- **Lookup:** EccDB was 2.9× faster for instance names and 3.5× faster for regular net names. OpenDB was 2.8× faster for a pin on a known instance and 3.4× faster for a net from a known pin.
- **First edit:** creating the first 20,000 instances took 1,208 ms in EccDB and 19 ms in OpenDB. The second batch took 12 ms and 18 ms respectively.

## Storage and restoration

Both programs imported the same LEF and 32.67 GB DEF, saved an archive, released the database and reloaded it in the same process. Each ran once with a warm page cache. Write times exclude forced disk flushes.

| Metric | EccDB | OpenDB |
| --- | ---: | ---: |
| DEF import | 824.47 s | 745.24 s |
| Peak RSS over the complete run | 49.12 GiB | 25.21 GiB |
| RSS after DEF import | 42.53 GiB | 25.20 GiB |
| Archive size (three EDB files / one ODB file) | 25.55 GiB | 19.05 GiB |
| Binary write | 41.08 s | 97.99 s |
| Binary read | 45.75 s | 109.54 s |
| RSS after read | 40.51 GiB | 25.17 GiB |

Both restored designs passed checks on 272 cross-tile nets covering 3,896 endpoints, 798 added segments and 526 added vias.

## API performance

The databases ran sequentially on the same logical core. Times are **milliseconds per batch**. Tree construction and wire decoding ran once; other measurements report the median of three rounds. Loading, sample preparation and validation were timed separately from the operations.

### Random lookup and connectivity

Both runs used the same random samples: one million distinct instance names and one million distinct regular nets with one instance terminal per net. All lookups succeeded.

| Operation | Starts per round | EccDB (ms) | OpenDB (ms) |
| --- | ---: | ---: | ---: |
| Find instance by name | 1,000,000 | 242.142 | 692.066 |
| Find regular net by name | 1,000,000 | 226.730 | 786.352 |
| Find pin by name on a known instance | 1,000,000 | 753.646 | 267.452 |
| Resolve net from a known pin | 1,000,000 | 121.654 | 35.299 |
| Enumerate terminals on a net and match a target | 1,000,000 | 224.114 | 566.564 |
| Net → terminal → owning instance → other terminals | 100,000 | 275.623 | 479.098 |

Each round enumerated 4,406,054 endpoints on regular nets. Counting each traversal path, the multi-hop query visited 2,500,067 other terminals, including supply pins.

### Full traversal

| Operation | Objects per round | EccDB (ms) | OpenDB (ms) |
| --- | ---: | ---: | ---: |
| Instances, accumulating a name digest | 10,792,848 | 125.451 | 174.431 |
| Regular nets, accumulating a name digest | 10,742,764 | 104.155 | 195.223 |
| Instance terminals, reading owner | 69,043,692 | 156.822 | 349.776 |
| Regular wire decode and Manhattan length (one pass) | 10,740,628 | 18,806.326 | 17,099.335 |

EccDB used `forEachShape` and OpenDB used `dbWireDecoder` on regular nets. Both reported 333,465,102 segments, 176,345,638 vias, 53,883,516 patch rectangles and 720,075,978,140 DBU of centerline Manhattan length.

### Batch edits

Each round created 20,000 `BUFX2` instances and 20,000 regular nets. It moved, connected and reconnected them before disconnection and deletion. Subsequent rounds used new names and reused storage within the same process.

| Operation per batch of 20,000 | EccDB (ms) | OpenDB (ms) |
| --- | ---: | ---: |
| Create instances and terminals | 12.054 | 17.736 |
| Create regular nets | 7.095 | 15.499 |
| Translate placed instances by 1,000 DBU along X | 2.823 | 1.288 |
| Connect input A | 0.722 | 0.362 |
| Reconnect to the next net | 0.843 | 0.408 |
| Disconnect | 0.887 | 0.240 |
| Delete empty nets | 4.233 | 0.951 |
| Delete disconnected instances | 8.686 | 8.548 |

**First-use costs differ from subsequent rounds.** EccDB spent more time on the first instance batch and less than OpenDB on each subsequent batch.

| Operation and database | Round 1 (ms) | Round 2 (ms) | Round 3 (ms) |
| --- | ---: | ---: | ---: |
| Create instances · EccDB | 1,208.046 | 12.054 | 11.730 |
| Create instances · OpenDB | 19.210 | 17.736 | 16.136 |
| Create regular nets · EccDB | 148.087 | 7.095 | 7.045 |
| Create regular nets · OpenDB | 20.853 | 15.499 | 14.869 |

The movement measurement covers position updates only: `updateInstance` in EccDB and `setLocation` plus `setPlacementStatus` in OpenDB.

### Instance spatial queries

The first two columns use the same external static R-tree over placed instance bounds (Boost.Geometry `quadratic<16>`). The last column measures EccDB's native `prepare()` and `queryInstances()` separately.

| Operation | Batch size | EccDB static (ms) | OpenDB static (ms) | EccDB native (ms) |
| --- | ---: | ---: | ---: | ---: |
| Build instance index (one run) | 10,792,848 instances | 2,604.889 | 2,530.228 | 3,238.483 |
| 10 µm side | 4,096 windows | 8.896 | 8.561 | 9.166 |
| 100 µm side | 1,024 windows | 95.797 | 90.246 | 100.169 |
| 1,000 µm side | 128 windows | 1,526.614 | 1,425.211 | 1,559.439 |

Random square queries used closed-box intersections and returned sorted instance handles. The three batches produced 120,537, 2,190,637 and 27,412,471 hits respectively. All three implementations agreed on hit counts and instance-name digests.

## Design and environment

- **Construction:** [ISPD Test10 Team 12 routed output](testing.md#routed-test10-from-team-12) tiled in four columns and three rows, sharing technology and cell libraries. Each of 17 seams connected 16 pairs of regular nets. The design removed 544 top-level pins now connected internally and retained the original supply routing within each tile.
- **Size:** 10,792,848 instances, 69,043,692 instance terminals, 38,108 top-level pins and 10,742,766 nets including two special nets.
- **Platform:** AMD EPYC 9654, Linux, GCC 13.3, C++20, `-O3 -DNDEBUG`. EccDB used 64-bit entities; OpenDB enabled `_GLIBCXX_ASSERTIONS`.
