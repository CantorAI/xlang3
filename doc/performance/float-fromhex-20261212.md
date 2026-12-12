# Native float.fromhex compatibility

Packaged Decimal imports need float.fromhex during initialization. Register the native class method with strict hexadecimal grammar, C-locale conversion, signed zero, subnormal/tie rounding, nonfinite values and overflow handling. Retain canonical float/string owners for saved descriptors, read stored Unicode subclass values, and construct float subclasses through their normal callable path. Invalid keywords raise TypeError.

Correctness validation compared the new fixture and 256 finite IEEE-754 round trips with CPython 3.14. Five existing float/Decimal fixtures pass against their committed XLang expectations, including the Python Context dictionary and dynamic override contracts. The packaged native XLang runtime imports Decimal, FastAPI and Uvicorn successfully. Both fixture harnesses include the new case.

A preserved Release baseline on shawn-XPS-15-9570 was isolated with its own relocated runtime libraries before engine changes. The candidate used the same Release build configuration; all compilation finished before measurement. The full default check_regression.py command passed all 11 cases with 21 paired samples, 5 warmups and the unchanged 10% per-case threshold.

Baseline runtime SHA256: af9bf2bad3fca449eed9bdfc9c035763c99d613abef08537efeadb7967d9b7ae.

Candidate runtime SHA256: 673052989d47a385dd00cccd5b68733591caf32bf83720d5eb9c352ea97ac041.

Candidate source SHA256: 061f990f3d06ee30d5f67ad465f819dc201b8c5cf37d8db17b0f946c46f168e6.

| Case | Candidate / baseline median | Result |
| --- | ---: | --- |
| local_slots | 0.9937x | pass |
| scalar_arithmetic | 1.0062x | pass |
| range_for | 1.0032x | pass |
| function_calls | 0.9957x | pass |
| class_construct | 0.9952x | pass |
| list_append | 0.9996x | pass |
| property_access | 1.0008x | pass |
| deepcopy_memo | 0.9868x | pass |
| json_dumps | 0.9856x | pass |
| gc_traversal | 1.0093x | pass |
| subparsers | 0.9908x | pass |

[Complete measured JSON report](data/float-fromhex-20261212/check_regression.json). Validation ran in [GitHub run 48967848304](https://github.com/CantorAI/CantorAIWorkspace/actions/runs/48967848304); the operational diagnostic deliberately stopped after its passing marker to prevent release publication. The temporary CI source edit was restored exactly after measurement.
