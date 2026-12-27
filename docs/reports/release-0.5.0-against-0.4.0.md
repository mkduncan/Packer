# 0.5.0 against 0.4.0: speed and memory

Generated from the `compare-linux.json` artifacts of the `bench.yml` compare runs listed in the tables: the released `0.4.0` program against commit `b531fbb`, whose program code is that of `0.5.0`; only documents and the description of a workflow changed after it. `ubuntu-24.04` runners, interleaved rounds, medians, 4 threads. Every archive was extracted and compared byte for byte. Speed is 0.4.0's time divided by the new time, so above 1 is faster. A peak is the highest of all rounds. No archive has a recovery record.

An archive names the program that wrote it, with its version. That is why the archives differ by a few bytes from those of `0.4.0`: built under the version number of `0.4.0`, the same code writes all 18 of them byte for byte alike (run [52062170116](https://github.com/mkduncan/Packer/actions/runs/52062170116)).

| Profile | Corpus | Archive size, 0.4.0 | Archive size, 0.5.0 | Change | Create speed | Extract speed | Extract, s | Create peak, MiB | Extract peak, MiB | Run |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---|
| Balanced | `silesia` | 57,256,448 | 57,256,420 | -28 B | 0.99 | 1.06 | 0.79 -> 0.74 | 539 -> 532 (0.99) | 344 -> 319 (0.93) | [52053663638](https://github.com/mkduncan/Packer/actions/runs/52053663638) |
| Balanced | `enwik8` | 30,884,511 | 30,884,511 | 0 B | 1.04 | 1.02 | 0.18 -> 0.18 | 348 -> 344 (0.99) | 138 -> 136 (0.98) | [52059868169](https://github.com/mkduncan/Packer/actions/runs/52059868169) |
| Balanced | `logs` | 7,129,789 | 7,129,789 | 0 B | 1.01 | 1.00 | 0.07 -> 0.07 | 111 -> 109 (0.98) | 50 -> 48 (0.96) | [52059873193](https://github.com/mkduncan/Packer/actions/runs/52059873193) |
| Balanced | `binaries` | 26,617,335 | 26,617,335 | 0 B | 1.00 | 0.99 | 0.13 -> 0.13 | 239 -> 237 (0.99) | 116 -> 114 (0.98) | [52059873193](https://github.com/mkduncan/Packer/actions/runs/52059873193) |
| Balanced | `docs-office` | 12,473,316 | 12,473,316 | 0 B | 1.01 | 1.28 | 0.55 -> 0.43 | 267 -> 265 (0.99) | 81 -> 55 (0.68) | [52053663638](https://github.com/mkduncan/Packer/actions/runs/52053663638) |
| Balanced | `sources` | 7,461,171 | 7,461,175 | +4 B | 1.00 | 0.99 | 0.26 -> 0.26 | 173 -> 171 (0.99) | 91 -> 89 (0.98) | [52053663638](https://github.com/mkduncan/Packer/actions/runs/52053663638) |
| Balanced | `public-text` | 819,779 | 819,779 | 0 B | 1.00 | 1.03 | 0.02 -> 0.02 | 42 -> 40 (0.95) | 23 -> 23 (1.00) | [52059873193](https://github.com/mkduncan/Packer/actions/runs/52059873193) |
| Balanced | `mixed` | 9,891,636 | 9,891,640 | +4 B | 0.99 | 0.95 | 0.22 -> 0.23 | 148 -> 147 (0.99) | 67 -> 71 (1.05) | [52053663638](https://github.com/mkduncan/Packer/actions/runs/52053663638) |
| Balanced | `wav-cc0` | 16,738,004 | 16,738,004 | 0 B | 1.00 | 1.01 | 0.16 -> 0.16 | 85 -> 83 (0.98) | 58 -> 56 (0.96) | [52059868169](https://github.com/mkduncan/Packer/actions/runs/52059868169) |
| Maximum | `silesia` | 44,614,032 | 44,614,036 | +4 B | 0.99 | 1.00 | 3.11 -> 3.12 | 1100 -> 1098 (1.00) | 439 -> 408 (0.93) | [52053663638](https://github.com/mkduncan/Packer/actions/runs/52053663638) |
| Maximum | `enwik8` | 21,630,324 | 21,630,324 | 0 B | 1.01 | 1.00 | 2.75 -> 2.76 | 733 -> 731 (1.00) | 342 -> 340 (0.99) | [52059868169](https://github.com/mkduncan/Packer/actions/runs/52059868169) |
| Maximum | `logs` | 4,599,443 | 4,599,443 | 0 B | 1.00 | 0.98 | 2.18 -> 2.22 | 263 -> 262 (0.99) | 110 -> 108 (0.98) | [52059873193](https://github.com/mkduncan/Packer/actions/runs/52059873193) |
| Maximum | `binaries` | 14,801,225 | 14,801,225 | 0 B | 0.98 | 1.00 | 0.66 -> 0.67 | 913 -> 912 (1.00) | 179 -> 177 (0.99) | [52059873193](https://github.com/mkduncan/Packer/actions/runs/52059873193) |
| Maximum | `docs-office` | 11,365,559 | 11,365,563 | +4 B | 1.00 | 1.30 | 0.64 -> 0.49 | 510 -> 523 (1.02) | 106 -> 77 (0.73) | [52053663638](https://github.com/mkduncan/Packer/actions/runs/52053663638) |
| Maximum | `sources` | 6,274,410 | 6,274,412 | +2 B | 1.00 | 0.91 | 0.36 -> 0.40 | 525 -> 523 (1.00) | 144 -> 143 (0.99) | [52053663638](https://github.com/mkduncan/Packer/actions/runs/52053663638) |
| Maximum | `public-text` | 706,149 | 706,149 | 0 B | 0.99 | 1.00 | 0.18 -> 0.18 | 78 -> 77 (0.98) | 28 -> 25 (0.92) | [52059873193](https://github.com/mkduncan/Packer/actions/runs/52059873193) |
| Maximum | `mixed` | 7,786,078 | 7,786,082 | +4 B | 0.99 | 1.00 | 0.74 -> 0.74 | 466 -> 465 (1.00) | 102 -> 100 (0.98) | [52053663638](https://github.com/mkduncan/Packer/actions/runs/52053663638) |
| Maximum | `wav-cc0` | 16,738,034 | 16,738,034 | 0 B | 1.03 | 1.00 | 0.16 -> 0.16 | 88 -> 86 (0.98) | 58 -> 56 (0.96) | [52059868169](https://github.com/mkduncan/Packer/actions/runs/52059868169) |

Corpora that extract in under half a second and looked slower in 5 rounds were measured again with 25 rounds:

| Profile | Corpus | Archive size, 0.4.0 | Archive size, 0.5.0 | Change | Create speed | Extract speed | Extract, s | Create peak, MiB | Extract peak, MiB | Run |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---|
| Maximum | `sources` | 6,274,410 | 6,274,412 | +2 B | 1.00 | 0.99 | 0.39 -> 0.39 | 528 -> 523 (0.99) | 147 -> 143 (0.97) | [52059878143](https://github.com/mkduncan/Packer/actions/runs/52059878143) |
| Balanced | `mixed` | 9,891,636 | 9,891,640 | +4 B | 1.00 | 1.01 | 0.19 -> 0.19 | 149 -> 147 (0.99) | 71 -> 73 (1.02) | [52059883529](https://github.com/mkduncan/Packer/actions/runs/52059883529) |

Processors: 52053663638: AMD EPYC 7763 64-Core Processor; 52059868169: AMD EPYC 9V74 80-Core Processor; 52059873193: Intel(R) Xeon(R) 6975P-C; 52059878143: AMD EPYC 7763 64-Core Processor; 52059883529: INTEL(R) XEON(R) PLATINUM 8573C.
