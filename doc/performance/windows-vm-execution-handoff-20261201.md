# Windows VM execution-lock handoffs

At the existing voluntary VM poll, Windows now gives a waiting thread several opportunities to acquire the execution lock. The VM releases and restores its existing guard around the handoff. The retry stops when the waiter count clears or the 100-microsecond budget expires, including when a canceled native waiter leaves the count set. The existing monitoring refresh follows reacquisition.

During a delayed FastAPI startup, two debugger snapshots recorded 2,054 completed main-thread yields. Another thread acquired the execution lock during 34 of them. The server thread moved from a host mutex wait into nested Python imports, and the setup eventually finished. These unscored snapshots guided the change.

## Official FastAPI worker

The unchanged pyperformance 1.14.0 FastAPI worker ran in ABBA and BAAB blocks with a 90-second process deadline. The accepted comparison was `28b3fb4e2eb5709a89615b69abd980ad0c98cdd7`. Both XLang3 images used the same Windows launcher, pure-Python dependencies, and existing native extension.

| Runtime | Workers completed | Successful worker elapsed range | Median request batch |
| --- | ---: | ---: | ---: |
| Accepted XLang3 | 3 of 4 | 19.94–42.57 s | 5.481 s |
| Candidate XLang3 | 4 of 4 | 9.48–10.69 s | 5.509 s |
| CPython 3.14.7 | 8 of 8 | 5.76–6.36 s | 0.435 s |

The accepted run that failed exited with a Windows access violation, `0xC0000005`. The worker elapsed times include setup and teardown. Request-batch values cover 150 requests after setup and show how much throughput work remains.

An independent managed `pyperformance --fast` run completed 20 timed values on each interpreter. The mean request-batch time was 5.86 seconds for the candidate and 0.433 seconds for CPython 3.14.7. Pyperf reported a stability warning for both measurements.

## Regression checks

The 11 fixed regression cases passed with matched empty bytecode caches and writes disabled. Every 95% interval included parity. Three additional unchanged pyperformance workers were run in seven balanced blocks each, with one warmup block and 96 total workers.

| Official benchmark | Candidate / accepted elapsed ratio | 95% interval |
| --- | ---: | ---: |
| `concurrent_imap` (`bench_thread_pool`) | 0.9909 | 0.9697–1.0168 |
| `asyncio_websockets` | 0.9931 | 0.9914–1.0047 |
| `spectral_norm` | 0.9987 | 0.9919–1.0084 |

The 64 fixed-path Release CTests and eight alias-independent CLI checks passed, including LRPC timeout recovery and server exit. The new Windows VM handoff test uses call-free two-way waits to verify both threads advance, joins the worker, and checks thread-local state and an exception held across nested `exec`. The Windows `python.exe` alias was verified by its package hash. All 20,879 DLL export names and ordinals matched the accepted Release.

[Measurements and verification data](data/windows-vm-execution-handoff-20261201.json)
