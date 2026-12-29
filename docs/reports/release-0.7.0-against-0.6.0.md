# 0.7.0 against 0.6.0: size, speed and memory

Generated from the job logs of the `bench.yml` compare runs listed in the tables: the released `0.6.0` program against commit `cc51dc8`. After it only documents changed. `ubuntu-24.04` runners, interleaved rounds, medians of five, 4 threads. Every archive was extracted and compared byte for byte. Speed is 0.6.0's time divided by the new time, so above 1 is faster. A peak is the highest of all rounds. No archive has a recovery record.

GIF images and texts with Base64 are stored decoded in every profile with transformations (D-0100, D-0101). `silesia` changes because two of its files hold 795 GIF images. The other archives are 30 to 48 bytes larger, because an archive now names its profile (D-0098).

| Profile | Corpus | Archive size, 0.6.0 | Archive size, 0.7.0 | Change | Create speed | Extract speed | Create, s | Extract, s | Create peak, MiB | Extract peak, MiB | Run |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| Balanced | `silesia` | 57,256,440 | 57,010,967 | -0.43% | 0.88 | 0.88 | 6.56 -> 7.46 | 0.78 -> 0.89 | 535 -> 487 (0.91) | 319 -> 327 (1.03) | [52532759265](https://github.com/mkduncan/Packer/actions/runs/52532759265) |
| Balanced | `enwik8` | 30,884,511 | 30,884,547 | +36 B | 1.02 | 1.02 | 3.03 -> 2.97 | 0.24 -> 0.23 | 374 -> 376 (1.01) | 137 -> 135 (0.99) | [52532763024](https://github.com/mkduncan/Packer/actions/runs/52532763024) |
| Balanced | `logs` | 7,129,789 | 7,129,825 | +36 B | 0.98 | 0.98 | 0.93 -> 0.95 | 0.10 -> 0.11 | 110 -> 109 (0.99) | 50 -> 48 (0.96) | [52532766917](https://github.com/mkduncan/Packer/actions/runs/52532766917) |
| Balanced | `binaries` | 26,617,335 | 26,617,371 | +36 B | 1.00 | 1.05 | 1.15 -> 1.15 | 0.20 -> 0.19 | 238 -> 237 (1.00) | 115 -> 113 (0.98) | [52532766917](https://github.com/mkduncan/Packer/actions/runs/52532766917) |
| Balanced | `docs-office` | 12,473,316 | 12,473,348 | +32 B | 1.01 | 1.00 | 3.22 -> 3.19 | 0.46 -> 0.46 | 271 -> 265 (0.98) | 61 -> 57 (0.93) | [52532759265](https://github.com/mkduncan/Packer/actions/runs/52532759265) |
| Balanced | `sources` | 7,461,157 | 7,461,199 | +42 B | 1.00 | 1.01 | 2.53 -> 2.53 | 0.28 -> 0.28 | 173 -> 167 (0.97) | 92 -> 89 (0.97) | [52532759265](https://github.com/mkduncan/Packer/actions/runs/52532759265) |
| Balanced | `public-text` | 819,779 | 819,815 | +36 B | 0.99 | 1.02 | 0.15 -> 0.15 | 0.03 -> 0.02 | 42 -> 40 (0.95) | 23 -> 23 (1.00) | [52532766917](https://github.com/mkduncan/Packer/actions/runs/52532766917) |
| Balanced | `mixed` | 9,891,640 | 9,891,674 | +34 B | 1.01 | 0.94 | 1.68 -> 1.67 | 0.23 -> 0.24 | 148 -> 146 (0.99) | 70 -> 73 (1.04) | [52532759265](https://github.com/mkduncan/Packer/actions/runs/52532759265) |
| Balanced | `wav-cc0` | 16,738,004 | 16,738,042 | +38 B | 1.00 | 1.00 | 1.81 -> 1.82 | 0.20 -> 0.20 | 84 -> 83 (0.99) | 58 -> 55 (0.95) | [52532763024](https://github.com/mkduncan/Packer/actions/runs/52532763024) |
| Balanced | `gif-docs` | 24,140,421 | 19,844,481 | -17.80% | 0.02 | 0.06 | 0.14 -> 8.56 | 0.06 -> 1.05 | 86 -> 199 (2.31) | 56 -> 157 (2.80) | [52532770878](https://github.com/mkduncan/Packer/actions/runs/52532770878) |
| Balanced | `base64-text` | 25,687,995 | 19,537,972 | -23.94% | 0.04 | 0.02 | 1.08 -> 27.48 | 0.15 -> 6.71 | 233 -> 396 (1.70) | 70 -> 358 (5.11) | [52532770878](https://github.com/mkduncan/Packer/actions/runs/52532770878) |
| Maximum | `silesia` | 44,614,036 | 43,156,466 | -3.27% | 0.60 | 0.84 | 151.76 -> 252.18 | 3.27 -> 3.90 | 1098 -> 1193 (1.09) | 409 -> 436 (1.07) | [52532759265](https://github.com/mkduncan/Packer/actions/runs/52532759265) |
| Maximum | `enwik8` | 21,630,324 | 21,630,360 | +36 B | 0.98 | 0.99 | 20.88 -> 21.34 | 3.38 -> 3.42 | 732 -> 730 (1.00) | 342 -> 340 (0.99) | [52532763024](https://github.com/mkduncan/Packer/actions/runs/52532763024) |
| Maximum | `logs` | 4,599,443 | 4,599,479 | +36 B | 1.02 | 0.96 | 9.34 -> 9.16 | 2.69 -> 2.79 | 263 -> 261 (0.99) | 110 -> 108 (0.98) | [52532766917](https://github.com/mkduncan/Packer/actions/runs/52532766917) |
| Maximum | `binaries` | 14,801,225 | 14,801,259 | +34 B | 1.04 | 1.00 | 56.54 -> 54.18 | 0.83 -> 0.83 | 913 -> 911 (1.00) | 178 -> 176 (0.99) | [52532766917](https://github.com/mkduncan/Packer/actions/runs/52532766917) |
| Maximum | `docs-office` | 11,365,561 | 11,365,595 | +34 B | 1.02 | 1.02 | 83.20 -> 81.41 | 0.52 -> 0.51 | 518 -> 530 (1.02) | 79 -> 76 (0.96) | [52532759265](https://github.com/mkduncan/Packer/actions/runs/52532759265) |
| Maximum | `sources` | 6,274,398 | 6,274,446 | +48 B | 0.98 | 1.01 | 77.54 -> 79.03 | 0.40 -> 0.40 | 528 -> 526 (1.00) | 150 -> 142 (0.95) | [52532759265](https://github.com/mkduncan/Packer/actions/runs/52532759265) |
| Maximum | `public-text` | 706,149 | 706,185 | +36 B | 1.00 | 0.98 | 3.02 -> 3.02 | 0.20 -> 0.21 | 78 -> 76 (0.97) | 27 -> 25 (0.93) | [52532766917](https://github.com/mkduncan/Packer/actions/runs/52532766917) |
| Maximum | `mixed` | 7,786,086 | 7,786,116 | +30 B | 0.95 | 0.97 | 31.97 -> 33.63 | 1.01 -> 1.04 | 438 -> 438 (1.00) | 103 -> 99 (0.96) | [52532759265](https://github.com/mkduncan/Packer/actions/runs/52532759265) |
| Maximum | `wav-cc0` | 16,738,034 | 16,738,068 | +34 B | 1.00 | 1.01 | 1.82 -> 1.82 | 0.20 -> 0.20 | 87 -> 86 (0.99) | 58 -> 55 (0.95) | [52532763024](https://github.com/mkduncan/Packer/actions/runs/52532763024) |
| Maximum | `gif-docs` | 24,140,567 | 16,746,270 | -30.63% | 0.00 | 0.02 | 0.14 -> 282.80 | 0.06 -> 4.07 | 86 -> 938 (10.91) | 56 -> 323 (5.77) | [52532770878](https://github.com/mkduncan/Packer/actions/runs/52532770878) |
| Maximum | `base64-text` | 25,092,587 | 17,744,077 | -29.29% | 0.76 | 0.02 | 122.12 -> 160.55 | 0.44 -> 22.30 | 625 -> 1115 (1.78) | 143 -> 438 (3.06) | [52532770878](https://github.com/mkduncan/Packer/actions/runs/52532770878) |

Rows that were more than 3% slower in five rounds, the two new kinds of file aside, were measured again with more. The first two rows are of commit `0bf2b80`, whose code for these files is the same:

| Profile | Corpus | Rounds | Create speed | Extract speed | Create, s | Extract, s | Create peak, MiB | Extract peak, MiB | Run |
|---|---|---:|---:|---:|---:|---:|---:|---:|---|
| Maximum | `logs` | 25 | 1.00 | 0.99 | 8.35 -> 8.38 | 2.38 -> 2.40 | 263 -> 261 (0.99) | 110 -> 108 (0.98) | [52484932100](https://github.com/mkduncan/Packer/actions/runs/52484932100) |
| Balanced | `mixed` | 25 | 1.00 | 1.01 | 1.43 -> 1.43 | 0.23 -> 0.22 | 148 -> 147 (0.99) | 75 -> 70 (0.93) | [52493628676](https://github.com/mkduncan/Packer/actions/runs/52493628676) |
| Maximum | `mixed` | 15 | 1.00 | 0.99 | 22.42 -> 22.44 | 0.64 -> 0.65 | 450 -> 460 (1.02) | 104 -> 101 (0.97) | [52547069866](https://github.com/mkduncan/Packer/actions/runs/52547069866) |
| Balanced | `silesia` | 15 | 0.95 | 0.89 | 6.16 -> 6.48 | 0.75 -> 0.84 | 541 -> 439 (0.81) | 321 -> 328 (1.02) | [52547080059](https://github.com/mkduncan/Packer/actions/runs/52547080059) |
