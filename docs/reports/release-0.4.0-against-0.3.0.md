# 0.4.0 against 0.3.0: speed and memory

Generated from the `compare-linux.json` artifacts of the three `bench.yml` compare runs listed in the table: the released `0.3.0` program against commit `1853e0b`, whose program code is that of `0.4.0`; only documents changed after it. `ubuntu-24.04` runners, 5 interleaved rounds, medians, 4 threads. Every archive was extracted and compared byte for byte. Speed is 0.3.0's time divided by the new time, so more than 1 is faster. Peak memory is the highest of the rounds.

| Profile | Corpus | Archive size, 0.3.0 | Archive size, 0.4.0 | Change | Create speed | Extract speed | Extract, s | Create peak, MiB | Extract peak, MiB | Run |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---|
| Balanced | `silesia` | 57,255,660 | 57,256,448 | +0.001% | 1.01 | 1.00 | 0.56 -> 0.57 | 537 -> 530 (0.99) | 344 -> 341 (0.99) | [51873430629](https://github.com/mkduncan/Packer/actions/runs/51873430629) |
| Balanced | `enwik8` | 30,884,511 | 30,884,511 | identical | 1.07 | 1.03 | 0.25 -> 0.24 | 381 -> 378 (0.99) | 138 -> 135 (0.98) | [51875112565](https://github.com/mkduncan/Packer/actions/runs/51875112565) |
| Balanced | `logs` | 7,129,789 | 7,129,789 | identical | 1.01 | 0.98 | 0.10 -> 0.10 | 110 -> 109 (0.98) | 50 -> 48 (0.95) | [51875112565](https://github.com/mkduncan/Packer/actions/runs/51875112565) |
| Balanced | `binaries` | 26,617,335 | 26,617,335 | identical | 1.01 | 1.00 | 0.19 -> 0.19 | 238 -> 237 (0.99) | 116 -> 114 (0.98) | [51875112565](https://github.com/mkduncan/Packer/actions/runs/51875112565) |
| Balanced | `docs-office` | 14,740,228 | 12,473,316 | -15.379% | 0.61 | 0.08 | 0.04 -> 0.44 | 282 -> 250 (0.89) | 42 -> 79 (1.86) | [51873430629](https://github.com/mkduncan/Packer/actions/runs/51873430629) |
| Balanced | `sources` | 7,461,143 | 7,461,171 | +28 B | 0.99 | 1.03 | 0.27 -> 0.26 | 173 -> 171 (0.99) | 104 -> 90 (0.86) | [51875112565](https://github.com/mkduncan/Packer/actions/runs/51875112565) |
| Balanced | `public-text` | 819,779 | 819,779 | identical | 1.01 | 1.02 | 0.02 -> 0.02 | 42 -> 40 (0.95) | 25 -> 25 (1.00) | [51875112565](https://github.com/mkduncan/Packer/actions/runs/51875112565) |
| Balanced | `mixed` | 9,891,642 | 9,891,636 | -6 B | 0.98 | 1.01 | 0.22 -> 0.22 | 148 -> 146 (0.99) | 72 -> 63 (0.87) | [51875112565](https://github.com/mkduncan/Packer/actions/runs/51875112565) |
| Balanced | `wav-cc0` | 16,738,004 | 16,738,004 | identical | 1.00 | 1.00 | 0.15 -> 0.15 | 84 -> 83 (0.98) | 59 -> 56 (0.94) | [51875115023](https://github.com/mkduncan/Packer/actions/runs/51875115023) |
| Maximum | `silesia` | 44,614,691 | 44,614,032 | -0.001% | 0.99 | 1.00 | 2.33 -> 2.33 | 1098 -> 1096 (1.00) | 435 -> 426 (0.98) | [51873430629](https://github.com/mkduncan/Packer/actions/runs/51873430629) |
| Maximum | `enwik8` | 21,630,324 | 21,630,324 | identical | 1.01 | 0.99 | 3.36 -> 3.38 | 732 -> 731 (1.00) | 342 -> 340 (0.99) | [51875112565](https://github.com/mkduncan/Packer/actions/runs/51875112565) |
| Maximum | `logs` | 4,599,443 | 4,599,443 | identical | 1.00 | 0.99 | 2.18 -> 2.21 | 263 -> 261 (0.99) | 110 -> 108 (0.98) | [51875112565](https://github.com/mkduncan/Packer/actions/runs/51875112565) |
| Maximum | `binaries` | 14,801,225 | 14,801,225 | identical | 1.00 | 1.00 | 0.85 -> 0.85 | 913 -> 912 (1.00) | 179 -> 165 (0.93) | [51875112565](https://github.com/mkduncan/Packer/actions/runs/51875112565) |
| Maximum | `docs-office` | 13,686,391 | 11,365,559 | -16.957% | 0.87 | 0.30 | 0.15 -> 0.52 | 371 -> 519 (1.40) | 61 -> 104 (1.71) | [51873430629](https://github.com/mkduncan/Packer/actions/runs/51873430629) |
| Maximum | `sources` | 6,274,418 | 6,274,410 | -8 B | 1.00 | 0.99 | 0.39 -> 0.39 | 525 -> 530 (1.01) | 147 -> 143 (0.97) | [51875112565](https://github.com/mkduncan/Packer/actions/runs/51875112565) |
| Maximum | `public-text` | 706,149 | 706,149 | identical | 1.00 | 1.00 | 0.20 -> 0.20 | 78 -> 76 (0.98) | 28 -> 25 (0.91) | [51875112565](https://github.com/mkduncan/Packer/actions/runs/51875112565) |
| Maximum | `mixed` | 7,786,080 | 7,786,078 | -2 B | 0.99 | 1.01 | 0.90 -> 0.90 | 434 -> 435 (1.00) | 105 -> 96 (0.92) | [51875112565](https://github.com/mkduncan/Packer/actions/runs/51875112565) |
| Maximum | `wav-cc0` | 16,738,034 | 16,738,034 | identical | 1.00 | 1.00 | 0.15 -> 0.15 | 88 -> 86 (0.98) | 60 -> 56 (0.92) | [51875115023](https://github.com/mkduncan/Packer/actions/runs/51875115023) |

Processors: 51873430629: Intel(R) Xeon(R) 6975P-C; 51875112565: AMD EPYC 7763 64-Core Processor; 51875115023: AMD EPYC 9V74 80-Core Processor.
