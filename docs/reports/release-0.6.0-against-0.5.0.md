# 0.6.0 against 0.5.0: speed and memory

Generated from the `compare-linux.json` artifacts of the `bench.yml` compare runs listed in the tables: the released `0.5.0` program against commit `1e98cf5`. After it, `src/engine/update.cpp`, files of the desktop program and tests still changed, beside the version number and documents (*corrected on 29 December 2026: this sentence said that only documents did*); `create` and `extract`, which the tables measure, do not use that code. `ubuntu-24.04` runners, interleaved rounds, medians, 4 threads. Every archive was extracted and compared byte for byte. Speed is 0.5.0's time divided by the new time, so above 1 is faster. A peak is the highest of all rounds. No archive has a recovery record.

Because commit `1e98cf5` still carried `VERSION 0.5.0` in `CMakeLists.txt`, all 18 archives across Balanced and Maximum are byte-for-byte identical (same SHA-256) to those written by the released `0.5.0` binary.

| Profile | Corpus | Archive size, 0.5.0 | Archive size, 0.6.0 | Change | Create speed | Extract speed | Extract, s | Create peak, MiB | Extract peak, MiB | Run |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---|
| Balanced | `silesia` | 57,256,420 | 57,256,420 | 0 B | 1.01 | 1.00 | 0.66 -> 0.66 | 522 -> 527 (1.01) | 320 -> 318 (0.99) | [52258127665](https://github.com/mkduncan/Packer/actions/runs/52258127665) |
| Balanced | `enwik8` | 30,884,511 | 30,884,511 | 0 B | 1.04 | 0.95 | 0.14 -> 0.15 | 335 -> 325 (0.97) | 138 -> 153 (1.11) | [52258131153](https://github.com/mkduncan/Packer/actions/runs/52258131153) |
| Balanced | `logs` | 7,129,789 | 7,129,789 | 0 B | 1.00 | 1.02 | 0.07 -> 0.07 | 111 -> 109 (0.98) | 51 -> 48 (0.96) | [52258134705](https://github.com/mkduncan/Packer/actions/runs/52258134705) |
| Balanced | `binaries` | 26,617,335 | 26,617,335 | 0 B | 1.00 | 1.00 | 0.13 -> 0.13 | 239 -> 237 (0.99) | 116 -> 114 (0.98) | [52258134705](https://github.com/mkduncan/Packer/actions/runs/52258134705) |
| Balanced | `docs-office` | 12,473,316 | 12,473,316 | 0 B | 1.01 | 1.00 | 0.41 -> 0.41 | 248 -> 246 (0.99) | 58 -> 55 (0.95) | [52258127665](https://github.com/mkduncan/Packer/actions/runs/52258127665) |
| Balanced | `sources` | 7,461,175 | 7,461,175 | 0 B | 1.00 | 1.05 | 0.22 -> 0.21 | 170 -> 167 (0.99) | 92 -> 90 (0.97) | [52258127665](https://github.com/mkduncan/Packer/actions/runs/52258127665) |
| Balanced | `public-text` | 819,779 | 819,779 | 0 B | 1.01 | 1.03 | 0.02 -> 0.02 | 42 -> 40 (0.95) | 24 -> 24 (1.00) | [52258134705](https://github.com/mkduncan/Packer/actions/runs/52258134705) |
| Balanced | `mixed` | 9,891,640 | 9,891,640 | 0 B | 0.99 | 1.05 | 0.22 -> 0.21 | 149 -> 146 (0.99) | 76 -> 69 (0.91) | [52258127665](https://github.com/mkduncan/Packer/actions/runs/52258127665) |
| Balanced | `wav-cc0` | 16,738,004 | 16,738,004 | 0 B | 1.01 | 1.02 | 0.11 -> 0.11 | 85 -> 83 (0.98) | 58 -> 56 (0.96) | [52258131153](https://github.com/mkduncan/Packer/actions/runs/52258131153) |
| Maximum | `silesia` | 44,614,036 | 44,614,036 | 0 B | 1.00 | 0.99 | 3.03 -> 3.04 | 1098 -> 1097 (1.00) | 410 -> 408 (1.00) | [52258127665](https://github.com/mkduncan/Packer/actions/runs/52258127665) |
| Maximum | `enwik8` | 21,630,324 | 21,630,324 | 0 B | 1.00 | 0.99 | 1.94 -> 1.96 | 733 -> 731 (1.00) | 342 -> 340 (0.99) | [52258131153](https://github.com/mkduncan/Packer/actions/runs/52258131153) |
| Maximum | `logs` | 4,599,443 | 4,599,443 | 0 B | 1.01 | 0.98 | 2.01 -> 2.05 | 263 -> 261 (0.99) | 111 -> 108 (0.98) | [52258134705](https://github.com/mkduncan/Packer/actions/runs/52258134705) |
| Maximum | `binaries` | 14,801,225 | 14,801,225 | 0 B | 0.96 | 1.00 | 0.66 -> 0.65 | 914 -> 912 (1.00) | 179 -> 177 (0.99) | [52258134705](https://github.com/mkduncan/Packer/actions/runs/52258134705) |
| Maximum | `docs-office` | 11,365,563 | 11,365,563 | 0 B | 0.99 | 1.01 | 0.47 -> 0.47 | 556 -> 542 (0.98) | 81 -> 78 (0.96) | [52258127665](https://github.com/mkduncan/Packer/actions/runs/52258127665) |
| Maximum | `sources` | 6,274,412 | 6,274,412 | 0 B | 1.00 | 0.99 | 0.37 -> 0.37 | 530 -> 527 (0.99) | 145 -> 142 (0.98) | [52258127665](https://github.com/mkduncan/Packer/actions/runs/52258127665) |
| Maximum | `public-text` | 706,149 | 706,149 | 0 B | 1.00 | 1.00 | 0.18 -> 0.18 | 78 -> 76 (0.97) | 28 -> 25 (0.91) | [52258134705](https://github.com/mkduncan/Packer/actions/runs/52258134705) |
| Maximum | `mixed` | 7,786,082 | 7,786,082 | 0 B | 1.01 | 1.00 | 0.80 -> 0.80 | 461 -> 433 (0.94) | 105 -> 102 (0.97) | [52258127665](https://github.com/mkduncan/Packer/actions/runs/52258127665) |
| Maximum | `wav-cc0` | 16,738,034 | 16,738,034 | 0 B | 1.02 | 1.01 | 0.11 -> 0.11 | 88 -> 86 (0.98) | 58 -> 56 (0.96) | [52258131153](https://github.com/mkduncan/Packer/actions/runs/52258131153) |

The two rows that showed >3% loss in 5 rounds (`enwik8` Balanced extraction in under half a second, and `binaries` Maximum creation with bimodal turbo variance) were measured again with more interleaved rounds:

| Profile | Corpus | Rounds | Archive size, 0.5.0 | Archive size, 0.6.0 | Change | Create speed | Extract speed | Extract, s | Create peak, MiB | Extract peak, MiB | Run |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| Balanced | `enwik8` | 25 | 30,884,511 | 30,884,511 | 0 B | 1.01 | 1.00 | 0.21 -> 0.21 | 381 -> 380 (1.00) | 151 -> 155 (1.03) | [52270336560](https://github.com/mkduncan/Packer/actions/runs/52270336560) |
| Maximum | `binaries` | 9 | 14,801,225 | 14,801,225 | 0 B | 1.00 | 0.96 | 0.57 -> 0.59 | 914 -> 912 (1.00) | 179 -> 177 (0.99) | [52270340082](https://github.com/mkduncan/Packer/actions/runs/52270340082) |

Processors: 52258127665: INTEL(R) XEON(R) PLATINUM 8573C; 52258131153: AMD EPYC 9V45 96-Core Processor; 52258134705: Intel(R) Xeon(R) 6975P-C; 52270336560: Intel(R) Xeon(R) Platinum 8370C CPU @ 2.80GHz; 52270340082: AMD EPYC 9V45 96-Core Processor.
