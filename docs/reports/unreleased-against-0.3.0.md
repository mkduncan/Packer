# Unreleased code against 0.3.0: size, speed and memory

**Superseded for `docs-office`, `mixed`, `sources` and `silesia`:** later commits changed how documents are stored and read (`D-0094`). Their figures are in [item3-docs-office-rounds-linux.txt](item3-docs-office-rounds-linux.txt) and [item3-other-corpora-linux.txt](item3-other-corpora-linux.txt).

Generated from the `compare-linux.json` artifacts of three `bench.yml` compare runs: the released `0.3.0` program against commit `95fd10c`, whose compression and extraction code is that of PR #60's last commit. Interleaved rounds (5, and 3 in run `51729512170`), medians, 4 threads. Speed is 0.3.0's time divided by the new time, so more than 1 is faster. Every archive was extracted and compared byte for byte.

`silesia` changes by a few hundred bytes because one of its files is a PDF.

| Profile | Corpus | Archive size, 0.3.0 | Archive size, new | Change | Create speed | Extract speed | Extract, s | Create peak, MiB | Extract peak, MiB | Run |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---|
| Balanced | `docs-office` | 14,740,228 | 12,430,028 | -15.673% | 0.59 | 0.11 | 0.04 -> 0.39 | 282 -> 322 (1.14) | 42 -> 232 (5.49) | [51729489270](https://github.com/mkduncan/Packer/actions/runs/51729489270) |
| Maximum | `docs-office` | 13,686,391 | 11,188,508 | -18.251% | 0.54 | 0.19 | 0.18 -> 0.95 | 372 -> 1026 (2.76) | 61 -> 202 (3.33) | [51729489270](https://github.com/mkduncan/Packer/actions/runs/51729489270) |
| Balanced | `sources` | 7,461,143 | 7,461,143 | identical | 1.00 | 1.02 | 0.20 -> 0.20 | 179 -> 171 (0.95) | 105 -> 98 (0.94) | [51729489270](https://github.com/mkduncan/Packer/actions/runs/51729489270) |
| Maximum | `sources` | 6,274,418 | 6,274,418 | identical | 1.00 | 1.00 | 0.35 -> 0.35 | 527 -> 527 (1.00) | 147 -> 145 (0.98) | [51729489270](https://github.com/mkduncan/Packer/actions/runs/51729489270) |
| Balanced | `mixed` | 9,891,642 | 9,891,642 | identical | 1.01 | 1.08 | 0.21 -> 0.19 | 148 -> 146 (0.99) | 72 -> 69 (0.97) | [51729489270](https://github.com/mkduncan/Packer/actions/runs/51729489270) |
| Maximum | `mixed` | 7,786,080 | 7,786,080 | identical | 1.00 | 1.00 | 0.75 -> 0.75 | 427 -> 433 (1.01) | 107 -> 104 (0.98) | [51729489270](https://github.com/mkduncan/Packer/actions/runs/51729489270) |
| Balanced | `silesia` | 57,255,660 | 57,256,424 | +0.001% | 1.00 | 1.00 | 0.59 -> 0.59 | 543 -> 535 (0.99) | 344 -> 341 (0.99) | [51729500624](https://github.com/mkduncan/Packer/actions/runs/51729500624) |
| Balanced | `enwik8` | 30,884,511 | 30,884,511 | identical | 0.96 | 0.98 | 0.17 -> 0.17 | 344 -> 341 (0.99) | 138 -> 135 (0.98) | [51729500624](https://github.com/mkduncan/Packer/actions/runs/51729500624) |
| Balanced | `binaries` | 26,617,335 | 26,617,335 | identical | 0.99 | 1.00 | 0.14 -> 0.14 | 239 -> 237 (0.99) | 116 -> 113 (0.98) | [51729500624](https://github.com/mkduncan/Packer/actions/runs/51729500624) |
| Balanced | `logs` | 7,129,789 | 7,129,789 | identical | 1.00 | 0.98 | 0.09 -> 0.09 | 111 -> 109 (0.98) | 50 -> 48 (0.95) | [51729500624](https://github.com/mkduncan/Packer/actions/runs/51729500624) |
| Balanced | `public-text` | 819,779 | 819,779 | identical | 1.00 | 1.03 | 0.02 -> 0.02 | 42 -> 40 (0.95) | 30 -> 30 (1.00) | [51729500624](https://github.com/mkduncan/Packer/actions/runs/51729500624) |
| Balanced | `wav-cc0` | 16,738,004 | 16,738,004 | identical | 1.00 | 1.00 | 0.16 -> 0.16 | 84 -> 83 (0.98) | 59 -> 57 (0.96) | [51729500624](https://github.com/mkduncan/Packer/actions/runs/51729500624) |
| Maximum | `silesia` | 44,614,691 | 44,614,038 | -0.001% | 0.99 | 0.99 | 2.30 -> 2.31 | 1099 -> 1097 (1.00) | 434 -> 432 (0.99) | [51729512170](https://github.com/mkduncan/Packer/actions/runs/51729512170) |
| Maximum | `binaries` | 14,801,225 | 14,801,225 | identical | 1.00 | 1.00 | 0.66 -> 0.66 | 913 -> 912 (1.00) | 179 -> 176 (0.99) | [51729512170](https://github.com/mkduncan/Packer/actions/runs/51729512170) |
| Maximum | `logs` | 4,599,443 | 4,599,443 | identical | 1.01 | 0.99 | 1.96 -> 1.98 | 263 -> 261 (0.99) | 110 -> 108 (0.98) | [51729512170](https://github.com/mkduncan/Packer/actions/runs/51729512170) |

Processors: 51729489270: INTEL(R) XEON(R) PLATINUM 8573C; 51729500624: AMD EPYC 9V74 80-Core Processor; 51729512170: Intel(R) Xeon(R) 6975P-C.
