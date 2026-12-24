# 0.3.0 against 0.2.5: speed and memory

Generated from the `compare-linux.json` artifacts of the `bench.yml` compare runs listed in the table: the released `0.2.5` program against commit `317772d`, whose program code differs from `0.3.0`'s only by the correction to the index limit (`1b9c75d`). `ubuntu-24.04` runners, 5 interleaved rounds, medians. Every archive was extracted and compared bit for bit. Speed is a ratio: above 1.00, `0.3.0` is faster. Memory is the highest peak of the 5 rounds.

| Profile | Corpus | Archive size, 0.2.5 | Archive size, 0.3.0 | Change | Create speed | Extract speed | Create peak, MiB | Extract peak, MiB | Run |
|---|---|---:|---:|---:|---:|---:|---:|---:|---|
| Balanced | `silesia` | 57,255,660 | 57,255,660 | identical | 1.41 | 1.00 | 504 -> 536 (1.06) | 343 -> 341 (0.99) | [51639538175](https://github.com/mkduncan/Packer/actions/runs/51639538175) |
| Balanced | `enwik8` | 30,884,511 | 30,884,511 | identical | 1.00 | 0.99 | 378 -> 376 (0.99) | 137 -> 136 (0.99) | [51639538175](https://github.com/mkduncan/Packer/actions/runs/51639538175) |
| Balanced | `logs` | 7,129,789 | 7,129,789 | identical | 0.99 | 1.01 | 110 -> 109 (0.99) | 50 -> 48 (0.96) | [51639538175](https://github.com/mkduncan/Packer/actions/runs/51639538175) |
| Balanced | `binaries` | 26,617,335 | 26,617,335 | identical | 1.68 | 1.00 | 336 -> 237 (0.70) | 116 -> 114 (0.98) | [51639538175](https://github.com/mkduncan/Packer/actions/runs/51639538175) |
| Balanced | `docs-office` | 14,740,228 | 14,740,228 | identical | 8.66 | 1.02 | 280 -> 280 (1.00) | 42 -> 40 (0.95) | [51639538175](https://github.com/mkduncan/Packer/actions/runs/51639538175) |
| Balanced | `sources` | 7,461,143 | 7,461,143 | identical | 5.45 | 1.83 | 173 -> 171 (0.99) | 68 -> 100 (1.48) | [51639538175](https://github.com/mkduncan/Packer/actions/runs/51639538175) |
| Balanced | `public-text` | 819,779 | 819,779 | identical | 1.03 | 1.00 | 42 -> 40 (0.95) | 31 -> 31 (1.00) | [51639538175](https://github.com/mkduncan/Packer/actions/runs/51639538175) |
| Balanced | `mixed` | 9,891,642 | 9,891,642 | identical | 1.64 | 1.77 | 149 -> 146 (0.98) | 65 -> 69 (1.07) | [51639538175](https://github.com/mkduncan/Packer/actions/runs/51639538175) |
| Balanced | `wav-cc0` | 16,738,004 | 16,738,004 | identical | 1.00 | 1.08 | 84 -> 83 (0.98) | 51 -> 57 (1.11) | [51639538175](https://github.com/mkduncan/Packer/actions/runs/51639538175) |
| Maximum | `silesia` | 44,929,826 | 44,614,687 | -0.701% | 0.78 | 2.33 | 1104 -> 1096 (0.99) | 470 -> 432 (0.92) | [51639525255](https://github.com/mkduncan/Packer/actions/runs/51639525255) |
| Maximum | `enwik8` | 21,629,832 | 21,630,324 | +0.002% | 0.97 | 1.00 | 732 -> 730 (1.00) | 342 -> 340 (1.00) | [51639529409](https://github.com/mkduncan/Packer/actions/runs/51639529409) |
| Maximum | `logs` | 4,599,143 | 4,599,443 | +0.007% | 1.01 | 0.99 | 267 -> 261 (0.98) | 110 -> 108 (0.98) | [51639529409](https://github.com/mkduncan/Packer/actions/runs/51639529409) |
| Maximum | `binaries` | 14,800,841 | 14,801,225 | +0.003% | 1.11 | 1.00 | 1062 -> 912 (0.86) | 179 -> 177 (0.99) | [51639529409](https://github.com/mkduncan/Packer/actions/runs/51639529409) |
| Maximum | `docs-office` | 13,686,241 | 13,686,391 | +0.001% | 1.17 | 0.99 | 361 -> 367 (1.02) | 61 -> 59 (0.97) | [51639533994](https://github.com/mkduncan/Packer/actions/runs/51639533994) |
| Maximum | `sources` | 6,273,988 | 6,274,418 | +0.007% | 1.14 | 1.70 | 554 -> 524 (0.95) | 117 -> 145 (1.24) | [51639533994](https://github.com/mkduncan/Packer/actions/runs/51639533994) |
| Maximum | `public-text` | 706,149 | 706,149 | identical | 1.00 | 1.00 | 78 -> 76 (0.98) | 28 -> 26 (0.93) | [51639533994](https://github.com/mkduncan/Packer/actions/runs/51639533994) |
| Maximum | `mixed` | 7,785,998 | 7,786,080 | +0.001% | 1.04 | 1.22 | 433 -> 431 (0.99) | 99 -> 103 (1.04) | [51639533994](https://github.com/mkduncan/Packer/actions/runs/51639533994) |
| Maximum | `wav-cc0` | 16,737,954 | 16,738,034 | +0.000% | 1.00 | 1.09 | 88 -> 86 (0.98) | 52 -> 58 (1.11) | [51639529409](https://github.com/mkduncan/Packer/actions/runs/51639529409) |

Processors: 51639525255: Intel(R) Xeon(R) 6973P-C; 51639529409: INTEL(R) XEON(R) PLATINUM 8573C; 51639533994: AMD EPYC 9V74 80-Core Processor; 51639538175: AMD EPYC 7763 64-Core Processor.
