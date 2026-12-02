# Fixed-width byte matching in `Pattern.findall`

For exact byte subjects and default bounds, `_sre` scans capture-free patterns with default flags and equal-width alternatives built from printable literals and explicit positive byte sets. The Shift-And matcher advances the alternatives in separate bit ranges, emits an owned byte string for each match, and resumes after the match. It borrows the immutable subject from the call arguments while scanning.

The Windows x64 build places the fast callback at the tail of `.text` and retains a separate entry for the generic matcher. The generic matcher's unwind range and both checked VM helper bodies matched the published build. All 20,879 DLL export names and ordinals matched.

## Official timing

The unchanged pyperformance 1.14.0 worker ran in alternating ABBA and BAAB blocks on Windows Release. Each block ran each engine twice. The table shows the median of the block times for each engine and the median paired speed ratio.

| `regex_dna` comparison | Reference | Candidate | Paired speedup |
| --- | ---: | ---: | ---: |
| Published XLang3, 7 blocks | 216.71 ms | 28.00 ms | 7.84× |
| CPython 3.14.7, 9 blocks | 137.19 ms | 27.43 ms | 5.00× |

The 95% interval for the speedup over CPython was 4.91–5.07×. An unscored observer on the original benchmark hashed the full ordered contents of 426 matches and 12 substitution results. The digests matched across CPython, published XLang3, and the candidate.

## Release validation

- All 11 fixed regression benchmarks passed with matching outputs. In the three focused fresh-process `function_calls` runs, the pooled candidate/reference elapsed ratio was 1.0052 with a 95% interval of 0.9992–1.0110. The repeated-body control was 0.9931 with a 95% interval of 0.9884–1.0034.
- All 64 fixed-path Release tests and eight CLI compatibility checks passed. The Windows launcher alias was checked by package hash.
- The `system_stdlib` fixture covers mixed alternatives, nonoverlapping matches, keyword bounds, and the full 64-bit matcher plan.

### Official controls

Each case used seven paired blocks. The longer `nbody` run swapped the two releases and used 15 blocks.

| Workload | Candidate / published elapsed | 95% interval |
| --- | ---: | ---: |
| `asyncio_websockets` | 0.9982 | 0.9976–1.0202 |
| `nbody`, longer comparison | 1.0018 | 0.9964–1.0048 |
| `regex_compile` | 0.9898 | 0.9806–0.9995 |
| `regex_v8` | 0.9894 | 0.9734–1.0015 |
| `regex_effbot` | 0.9556 | 0.9484–0.9751 |

All eight official FastAPI comparisons completed. The median time per 150-request batch was 5.48 seconds for the candidate, 5.51 seconds for published XLang3, and 0.463 seconds for CPython. All XLang3 workers used the approved Windows launcher.

The comparison release was `9f8affa7ec3a1d044f4e0345b02622e33fdeaae9`. The tested runtime DLL had SHA-256 `1acde00b2a15c23dfaa8959a0b31609a9e2649c8d3eb980fbbbc205d6e91faaa`.
