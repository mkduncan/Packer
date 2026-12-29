# 0.7.0 against 0.6.0: size, speed and memory

Generated from the job logs of the `bench.yml` compare runs listed in the tables: the released `0.6.0` program against commit `1c23fe1`, whose version number still was `0.6.0`. After it only that number, documents, CI scripts and a handler for the Windows debug build changed. `ubuntu-24.04` runners, interleaved rounds, medians of five, 4 threads. Every archive was extracted and compared byte for byte. Speed is 0.6.0's time divided by the new time, so above 1 is faster. A peak is the highest of all rounds. No archive has a recovery record.

GIF images and texts with Base64 are stored decoded in every profile with transformations, and audio as a TAK-X stream at Maximum and Extreme (D-0099, D-0100, D-0101). `silesia` changes because two of its files hold 795 GIF images. The other archives are 34 to 54 bytes larger, because an archive now names its profile (D-0098).

| Profile | Corpus | Archive size, 0.6.0 | Archive size, 0.7.0 | Change | Create speed | Extract speed | Create, s | Extract, s | Create peak, MiB | Extract peak, MiB | Run |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| Balanced | `silesia` | 57,256,440 | 57,010,945 | -0.43% | 0.97 | 0.88 | 7.22 -> 7.42 | 0.66 -> 0.76 | 527 -> 413 (0.78) | 319 -> 328 (1.03) | [52481243179](https://github.com/mkduncan/Packer/actions/runs/52481243179) |
| Balanced | `enwik8` | 30,884,511 | 30,884,547 | +36 B | 1.02 | 1.00 | 3.14 -> 3.06 | 0.17 -> 0.17 | 375 -> 364 (0.97) | 137 -> 135 (0.99) | [52481265071](https://github.com/mkduncan/Packer/actions/runs/52481265071) |
| Balanced | `logs` | 7,129,789 | 7,129,825 | +36 B | 0.99 | 0.98 | 0.88 -> 0.89 | 0.08 -> 0.08 | 110 -> 109 (0.99) | 50 -> 48 (0.96) | [52481276320](https://github.com/mkduncan/Packer/actions/runs/52481276320) |
| Balanced | `binaries` | 26,617,335 | 26,617,371 | +36 B | 1.02 | 1.02 | 1.83 -> 1.79 | 0.14 -> 0.14 | 238 -> 237 (1.00) | 116 -> 113 (0.97) | [52481276320](https://github.com/mkduncan/Packer/actions/runs/52481276320) |
| Balanced | `docs-office` | 12,473,316 | 12,473,350 | +34 B | 1.00 | 1.00 | 3.23 -> 3.23 | 0.41 -> 0.41 | 250 -> 247 (0.99) | 58 -> 53 (0.91) | [52481243179](https://github.com/mkduncan/Packer/actions/runs/52481243179) |
| Balanced | `sources` | 7,461,157 | 7,461,211 | +54 B | 1.00 | 1.03 | 2.52 -> 2.52 | 0.22 -> 0.21 | 173 -> 171 (0.99) | 92 -> 89 (0.97) | [52481243179](https://github.com/mkduncan/Packer/actions/runs/52481243179) |
| Balanced | `public-text` | 819,779 | 819,815 | +36 B | 0.99 | 1.01 | 0.13 -> 0.13 | 0.02 -> 0.02 | 42 -> 40 (0.95) | 23 -> 23 (1.00) | [52481276320](https://github.com/mkduncan/Packer/actions/runs/52481276320) |
| Balanced | `mixed` | 9,891,640 | 9,891,676 | +36 B | 0.99 | 0.96 | 1.54 -> 1.56 | 0.22 -> 0.23 | 148 -> 146 (0.99) | 72 -> 70 (0.97) | [52481243179](https://github.com/mkduncan/Packer/actions/runs/52481243179) |
| Balanced | `wav-cc0` | 16,738,004 | 16,738,042 | +38 B | 0.99 | 0.98 | 1.26 -> 1.28 | 0.12 -> 0.12 | 84 -> 83 (0.99) | 58 -> 56 (0.97) | [52481286394](https://github.com/mkduncan/Packer/actions/runs/52481286394) |
| Balanced | `gif-docs` | 24,140,421 | 19,844,481 | -17.80% | 0.01 | 0.05 | 0.11 -> 7.17 | 0.04 -> 0.80 | 86 -> 198 (2.30) | 56 -> 158 (2.82) | [52481253749](https://github.com/mkduncan/Packer/actions/runs/52481253749) |
| Balanced | `base64-text` | 25,687,995 | 19,537,980 | -23.94% | 0.04 | 0.02 | 0.85 -> 21.42 | 0.10 -> 4.74 | 229 -> 386 (1.69) | 70 -> 358 (5.11) | [52481253749](https://github.com/mkduncan/Packer/actions/runs/52481253749) |
| Maximum | `silesia` | 44,614,036 | 43,146,180 | -3.29% | 0.65 | 0.84 | 166.82 -> 257.90 | 3.08 -> 3.67 | 1099 -> 1185 (1.08) | 410 -> 436 (1.06) | [52481243179](https://github.com/mkduncan/Packer/actions/runs/52481243179) |
| Maximum | `enwik8` | 21,630,324 | 21,630,360 | +36 B | 0.99 | 1.00 | 20.85 -> 20.96 | 2.74 -> 2.74 | 732 -> 731 (1.00) | 342 -> 340 (0.99) | [52481265071](https://github.com/mkduncan/Packer/actions/runs/52481265071) |
| Maximum | `logs` | 4,599,443 | 4,599,479 | +36 B | 0.96 | 1.03 | 9.08 -> 9.47 | 2.98 -> 2.90 | 263 -> 261 (0.99) | 110 -> 108 (0.98) | [52481276320](https://github.com/mkduncan/Packer/actions/runs/52481276320) |
| Maximum | `binaries` | 14,801,225 | 14,801,259 | +34 B | 1.04 | 0.99 | 62.23 -> 59.68 | 0.69 -> 0.70 | 913 -> 912 (1.00) | 179 -> 161 (0.90) | [52481276320](https://github.com/mkduncan/Packer/actions/runs/52481276320) |
| Maximum | `docs-office` | 11,365,561 | 11,365,601 | +40 B | 0.99 | 1.00 | 78.58 -> 78.99 | 0.48 -> 0.48 | 527 -> 557 (1.06) | 80 -> 77 (0.96) | [52481243179](https://github.com/mkduncan/Packer/actions/runs/52481243179) |
| Maximum | `sources` | 6,274,398 | 6,274,434 | +36 B | 1.00 | 1.01 | 76.90 -> 76.67 | 0.37 -> 0.37 | 530 -> 528 (1.00) | 145 -> 142 (0.98) | [52481243179](https://github.com/mkduncan/Packer/actions/runs/52481243179) |
| Maximum | `public-text` | 706,149 | 706,185 | +36 B | 0.99 | 1.00 | 2.54 -> 2.57 | 0.18 -> 0.18 | 78 -> 76 (0.97) | 27 -> 25 (0.93) | [52481276320](https://github.com/mkduncan/Packer/actions/runs/52481276320) |
| Maximum | `mixed` | 7,786,086 | 7,786,120 | +34 B | 0.98 | 1.00 | 30.32 -> 30.81 | 0.84 -> 0.84 | 460 -> 438 (0.95) | 104 -> 100 (0.96) | [52481243179](https://github.com/mkduncan/Packer/actions/runs/52481243179) |
| Maximum | `wav-cc0` | 16,738,034 | 16,228,926 | -3.04% | 0.51 | 0.48 | 1.27 -> 2.51 | 0.12 -> 0.25 | 87 -> 143 (1.64) | 58 -> 59 (1.02) | [52481286394](https://github.com/mkduncan/Packer/actions/runs/52481286394) |
| Maximum | `gif-docs` | 24,140,567 | 16,746,274 | -30.63% | 0.00 | 0.01 | 0.10 -> 217.27 | 0.04 -> 3.36 | 86 -> 982 (11.42) | 56 -> 333 (5.95) | [52481253749](https://github.com/mkduncan/Packer/actions/runs/52481253749) |
| Maximum | `base64-text` | 25,092,587 | 17,744,083 | -29.29% | 0.92 | 0.02 | 113.92 -> 124.44 | 0.37 -> 16.54 | 626 -> 1127 (1.80) | 143 -> 439 (3.07) | [52481253749](https://github.com/mkduncan/Packer/actions/runs/52481253749) |

Rows of files without the new methods that were more than 3% slower in five rounds were measured again with more:

| Profile | Corpus | Rounds | Create speed | Extract speed | Create, s | Extract, s | Create peak, MiB | Extract peak, MiB | Run |
|---|---|---:|---:|---:|---:|---:|---:|---:|---|
| Maximum | `logs` | 25 | 1.00 | 0.99 | 8.35 -> 8.38 | 2.38 -> 2.40 | 263 -> 261 (0.99) | 110 -> 108 (0.98) | [52484932100](https://github.com/mkduncan/Packer/actions/runs/52484932100) |
| Balanced | `mixed` | 25 | 1.00 | 1.01 | 1.43 -> 1.43 | 0.23 -> 0.22 | 148 -> 147 (0.99) | 75 -> 70 (0.93) | [52493628676](https://github.com/mkduncan/Packer/actions/runs/52493628676) |
