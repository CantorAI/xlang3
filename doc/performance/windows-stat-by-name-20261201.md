# Windows host file stat performance

The fast path in `b68f548e` was withdrawn after the next full pyperformance
checkpoint. Independent paired runs of the official `asyncio_websockets` case
measured 2.59% and 3.42% higher elapsed time than `584a59b4`. The 41-block
repeat had a 95% interval of 2.93–3.83%. Two shared-code placement variants
were evaluated. The separated helper had an inconclusive repeat, and moving
the neighboring functions closer to their previous addresses still measured
3.03% higher elapsed time. The rollback restores the `584a59b4` filesystem
implementation. [Paired websocket results](data/windows-stat-by-name-20261201-websocket-rechecks.json)

The restored Release matched the `584a59b4` executable code sections. All 64
Release CTests and 12 file replacement checks passed. A new 21-block comparison
against `b68f548e` measured the restored build at 0.972× elapsed time, with a
95% interval of 0.930–1.002×. [Recovery results](data/windows-stat-by-name-20261201-websocket-rechecks.json)

## Withdrawn implementation

The withdrawn implementation read path attributes with `GetFileAttributesExW`
and used the by-name metadata API for ordinary local files. It accepted the
inode and timestamps once the two queries agreed on attributes and size. The
handle path supplied metadata whenever the API was unavailable or the file fell
outside those checks. [Windows API reference](https://learn.microsoft.com/en-us/windows/win32/api/winbase/nf-winbase-getfileinformationbyname)

## Performance

Two reversed runs of the unchanged pyperformance 1.14.0 `pathlib` workload
compared this Release candidate with CantorAI `main` at `584a59b4`. Each run
contains 20 timed values. The matched CPython 3.14.7 reference took 34.23 ms.

| Pair | Published XLang3 | Candidate XLang3 | Speedup | Samples |
| --- | ---: | ---: | ---: | --- |
| Published first | 537.12 ms | 400.57 ms | 1.34× | [Published](data/windows-stat-by-name-20261201-pathlib-published.json), [candidate](data/windows-stat-by-name-20261201-pathlib-candidate.json) |
| Candidate first | 578.65 ms | 419.90 ms | 1.38× | [Published](data/windows-stat-by-name-20261201-pathlib-repeat-published.json), [candidate](data/windows-stat-by-name-20261201-pathlib-repeat-candidate.json) |

[CPython samples](data/windows-stat-by-name-20261201-pathlib-cpython.json) · [Input and binary identities](data/windows-stat-by-name-20261201-identities.json)

The direct ReFS control measured 0.978× elapsed time for regular-file stat.
The directory and symlink interval estimates covered parity. The initial
missing-path estimate was 1.012×. Its independent 41-pair repeat measured
0.991×, with a 95% interval of 0.971–1.011×. [Stat controls](data/windows-stat-by-name-20261201-stat-controls.json) · [Missing-path repeat](data/windows-stat-by-name-20261201-stat-missing-41.json)

## Validation

- All 64 Release CTests passed on Windows x64 build 26300. An export comparison
  matched all 20,879 existing names and ordinals.
- ReFS and NTFS comparisons matched the published build across 35 cases covering
  regular files, directories, links, long names, missing paths, and unusual
  attributes. The ReFS corpus included genuine access denial. Twelve
  replacement checks verified fresh results after file mutation.
- All 11 fixed Python regression cases passed against both the published build
  and the frozen original Release. Independent 41-pair controls for
  `local_slots` and `range_for` produced intervals that covered parity.
  [Published gate](data/windows-stat-by-name-20261201-gate-published.json) · [Original gate](data/windows-stat-by-name-20261201-gate-original.json) · [41-pair controls](data/windows-stat-by-name-20261201-gate-controls-41.json)
- The isolated FastAPI check completed one of two XLang3 workers on the
  candidate and zero of two on the published build. All four CPython workers
  completed. The other XLang3 workers timed out at 45 seconds.
  [FastAPI worker outcomes](data/windows-stat-by-name-20261201-fastapi-isolated-status.json)
