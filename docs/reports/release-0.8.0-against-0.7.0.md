# 0.8.0 against 0.7.0: size, speed and memory

Generated from the job logs of the `bench.yml` compare runs listed in the tables. `ubuntu-24.04` runners, interleaved rounds, medians of five, 4 threads. Every archive was extracted and compared byte for byte. Speed is 0.7.0's time divided by the new time, so above 1 is faster. A peak is the highest of all rounds. No archive has a recovery record.

**What was measured:** runs `52728954425` and `52728957822` compare the released `0.7.0` program with commit `21686ee`, the other runs with `9e67c11`. Between the two, `update` was put back to the code of `0.7.0`, inputs that are rebuilt side by side got a limit for their memory, and the columns of JSON are found with less memory. After `21686ee`, the blocks of such inputs are no longer kept, and pictures inside other rebuilt inputs are left to one thread. What is written into an archive did not change in either step.

GIF images and pictures in Base64 are packed another way (D-0102), and CSV and JSON-lines files are stored by columns (D-0103). `silesia` changes because two of its files hold 795 GIF images, and `two-releases` and `two-releases-large` hold pictures and tables too.

| Profile | Corpus | Archive size, 0.7.0 | Archive size, 0.8.0 | Change | Create speed | Extract speed | Create, s | Extract, s | Create peak, MiB | Extract peak, MiB | Run |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| Balanced | `silesia` | 57,010,967 | 56,994,808 | -0.03% | 0.97 | 0.99 | 5.37 -> 5.55 | 0.60 -> 0.60 | 428 -> 458 (1.07) | 330 -> 328 (0.99) | [52709859360](https://github.com/mkduncan/Packer/actions/runs/52709859360) |
| Balanced | `enwik8` | 30,884,547 | 30,884,547 | +0 B | 1.05 | 1.00 | 2.19 -> 2.10 | 0.13 -> 0.13 | 348 -> 364 (1.05) | 137 -> 135 (0.99) | [52709862663](https://github.com/mkduncan/Packer/actions/runs/52709862663) |
| Balanced | `logs` | 7,129,825 | 7,129,825 | +0 B | 0.96 | 0.98 | 0.76 -> 0.80 | 0.08 -> 0.08 | 110 -> 108 (0.98) | 50 -> 48 (0.96) | [52709869099](https://github.com/mkduncan/Packer/actions/runs/52709869099) |
| Balanced | `binaries` | 26,617,371 | 26,617,371 | +0 B | 1.00 | 1.00 | 1.04 -> 1.04 | 0.14 -> 0.14 | 239 -> 236 (0.99) | 116 -> 113 (0.97) | [52709872385](https://github.com/mkduncan/Packer/actions/runs/52709872385) |
| Balanced | `docs-office` | 12,473,348 | 12,473,350 | +2 B | 1.04 | 1.01 | 2.55 -> 2.44 | 0.35 -> 0.34 | 258 -> 256 (0.99) | 55 -> 53 (0.96) | [52728957822](https://github.com/mkduncan/Packer/actions/runs/52728957822) |
| Balanced | `sources` | 7,461,199 | 7,461,199 | +0 B | 1.03 | 1.03 | 2.04 -> 1.99 | 0.22 -> 0.22 | 168 -> 174 (1.04) | 92 -> 89 (0.97) | [52709865879](https://github.com/mkduncan/Packer/actions/runs/52709865879) |
| Balanced | `public-text` | 819,815 | 819,815 | +0 B | 0.99 | 1.02 | 0.13 -> 0.13 | 0.02 -> 0.02 | 42 -> 40 (0.95) | 23 -> 23 (1.00) | [52709869099](https://github.com/mkduncan/Packer/actions/runs/52709869099) |
| Balanced | `mixed` | 9,891,674 | 9,891,672 | -2 B | 1.00 | 0.96 | 1.33 -> 1.33 | 0.18 -> 0.19 | 148 -> 157 (1.06) | 72 -> 68 (0.94) | [52728957822](https://github.com/mkduncan/Packer/actions/runs/52728957822) |
| Balanced | `wav-cc0` | 16,738,042 | 16,738,040 | -2 B | 0.99 | 0.99 | 1.56 -> 1.58 | 0.16 -> 0.16 | 84 -> 82 (0.98) | 58 -> 55 (0.95) | [52709872385](https://github.com/mkduncan/Packer/actions/runs/52709872385) |
| Balanced | `gif-docs` | 19,844,481 | 19,193,873 | -3.28% | 1.18 | 1.03 | 7.17 -> 6.08 | 0.91 -> 0.88 | 197 -> 330 (1.68) | 159 -> 236 (1.48) | [52728954425](https://github.com/mkduncan/Packer/actions/runs/52728954425) |
| Balanced | `base64-text` | 19,537,972 | 18,939,827 | -3.06% | 1.01 | 2.07 | 21.66 -> 21.34 | 5.07 -> 2.44 | 396 -> 447 (1.13) | 361 -> 399 (1.11) | [52728954425](https://github.com/mkduncan/Packer/actions/runs/52728954425) |
| Balanced | `tables` | 12,673,956 | 11,848,299 | -6.51% | 0.87 | 0.49 | 1.49 -> 1.71 | 0.12 -> 0.24 | 315 -> 236 (0.75) | 100 -> 106 (1.06) | [52728957822](https://github.com/mkduncan/Packer/actions/runs/52728957822) |
| Balanced | `two-releases` | 13,924,722 | 13,922,646 | -0.01% | 1.03 | 1.10 | 3.81 -> 3.69 | 0.27 -> 0.24 | 225 -> 270 (1.20) | 114 -> 111 (0.97) | [52709872385](https://github.com/mkduncan/Packer/actions/runs/52709872385) |
| Balanced | `two-releases-large` | 28,257,668 | 28,013,650 | -0.86% | 0.99 | 0.99 | 15.38 -> 15.53 | 1.10 -> 1.11 | 386 -> 396 (1.03) | 235 -> 265 (1.13) | [52709878409](https://github.com/mkduncan/Packer/actions/runs/52709878409) |
| Maximum | `silesia` | 43,156,466 | 43,157,941 | +0.00% | 1.32 | 1.16 | 206.69 -> 156.81 | 2.80 -> 2.40 | 1222 -> 1260 (1.03) | 438 -> 499 (1.14) | [52709859360](https://github.com/mkduncan/Packer/actions/runs/52709859360) |
| Maximum | `enwik8` | 21,630,360 | 21,630,360 | +0 B | 1.01 | 1.00 | 14.69 -> 14.58 | 1.90 -> 1.90 | 732 -> 731 (1.00) | 342 -> 340 (0.99) | [52709862663](https://github.com/mkduncan/Packer/actions/runs/52709862663) |
| Maximum | `logs` | 4,599,479 | 4,599,479 | +0 B | 0.98 | 1.00 | 7.72 -> 7.88 | 2.24 -> 2.25 | 263 -> 261 (0.99) | 110 -> 108 (0.98) | [52709869099](https://github.com/mkduncan/Packer/actions/runs/52709869099) |
| Maximum | `binaries` | 14,801,259 | 14,801,259 | +0 B | 0.99 | 0.99 | 62.35 -> 62.76 | 0.69 -> 0.70 | 913 -> 912 (1.00) | 179 -> 176 (0.98) | [52709872385](https://github.com/mkduncan/Packer/actions/runs/52709872385) |
| Maximum | `docs-office` | 11,365,595 | 11,365,599 | +4 B | 1.08 | 1.01 | 63.44 -> 59.00 | 0.40 -> 0.40 | 521 -> 549 (1.05) | 79 -> 78 (0.99) | [52728957822](https://github.com/mkduncan/Packer/actions/runs/52728957822) |
| Maximum | `sources` | 6,274,446 | 6,274,446 | +0 B | 1.03 | 0.99 | 61.57 -> 59.82 | 0.33 -> 0.33 | 534 -> 537 (1.01) | 144 -> 145 (1.01) | [52709865879](https://github.com/mkduncan/Packer/actions/runs/52709865879) |
| Maximum | `public-text` | 706,185 | 706,185 | +0 B | 1.00 | 1.01 | 2.46 -> 2.46 | 0.17 -> 0.17 | 78 -> 76 (0.97) | 27 -> 25 (0.93) | [52709869099](https://github.com/mkduncan/Packer/actions/runs/52709869099) |
| Maximum | `mixed` | 7,786,116 | 7,786,114 | -2 B | 1.07 | 0.96 | 23.87 -> 22.39 | 0.67 -> 0.69 | 436 -> 467 (1.07) | 102 -> 97 (0.95) | [52728957822](https://github.com/mkduncan/Packer/actions/runs/52728957822) |
| Maximum | `wav-cc0` | 16,738,068 | 16,738,068 | +0 B | 0.98 | 0.99 | 1.54 -> 1.58 | 0.16 -> 0.16 | 87 -> 85 (0.98) | 58 -> 55 (0.95) | [52709872385](https://github.com/mkduncan/Packer/actions/runs/52709872385) |
| Maximum | `gif-docs` | 16,746,270 | 16,488,687 | -1.54% | 3.58 | 0.96 | 219.98 -> 61.39 | 3.43 -> 3.57 | 944 -> 941 (1.00) | 326 -> 418 (1.28) | [52728954425](https://github.com/mkduncan/Packer/actions/runs/52728954425) |
| Maximum | `base64-text` | 17,744,077 | 15,881,249 | -10.50% | 0.77 | 2.01 | 132.78 -> 172.72 | 19.60 -> 9.77 | 1143 -> 1093 (0.96) | 452 -> 516 (1.14) | [52728954425](https://github.com/mkduncan/Packer/actions/runs/52728954425) |
| Maximum | `tables` | 9,768,551 | 9,043,729 | -7.42% | 0.74 | 1.54 | 54.82 -> 74.30 | 1.65 -> 1.07 | 497 -> 418 (0.84) | 225 -> 169 (0.75) | [52728957822](https://github.com/mkduncan/Packer/actions/runs/52728957822) |
| Maximum | `two-releases` | 12,449,121 | 12,449,157 | +36 B | 1.02 | 0.97 | 79.61 -> 78.39 | 0.33 -> 0.34 | 843 -> 857 (1.02) | 182 -> 181 (0.99) | [52709872385](https://github.com/mkduncan/Packer/actions/runs/52709872385) |
| Maximum | `two-releases-large` | 23,711,195 | 23,564,777 | -0.62% | 0.98 | 1.00 | 200.14 -> 203.66 | 2.42 -> 2.43 | 1134 -> 1191 (1.05) | 374 -> 363 (0.97) | [52709878409](https://github.com/mkduncan/Packer/actions/runs/52709878409) |

## Two rows again, with 25 rounds

In five rounds `logs` looked slower to create at Balanced, and `mixed` slower to extract at Maximum. In 25 rounds, on `9e67c11`, neither is.

| Profile | Corpus | Create speed | Extract speed | Create, s | Extract, s | Run |
|---|---|---:|---:|---:|---:|---|
| Balanced | `logs` | 1.00 | 1.00 | 0.75 -> 0.75 | 0.08 -> 0.08 | [52721274641](https://github.com/mkduncan/Packer/actions/runs/52721274641) |
| Maximum | `mixed` | 1.10 | 1.01 | 27.01 -> 24.53 | 0.76 -> 0.75 | [52721271542](https://github.com/mkduncan/Packer/actions/runs/52721271542) |
