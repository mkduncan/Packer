# 0.9.0 against 0.8.0: size, speed and memory

Generated from the job logs of the `bench.yml` compare runs listed in the table. `ubuntu-24.04` runners, interleaved rounds, medians of five, 4 threads. Every archive was extracted and compared byte for byte. Speed is 0.8.0's time divided by the new time, so above 1 is faster. A peak is the highest of all rounds. No archive has a recovery record.

**What was measured:** the released `0.8.0` program against commit `d7a93a2`, and for `two-releases-large` against `eab7aca`. After these, `delete`, the time that the display shows, texts, and the version changed. What `create` writes into an archive did not.

At Maximum, WAVE and AIFF audio is stored as TAK-X instead of FLAC (D-0110), which is what `wav-cc0` shows. The cells of tables have blocks of their own (D-0108), which changes `tables` and `silesia`.

| Profile | Corpus | Archive size, 0.8.0 | Archive size, 0.9.0 | Change | Create speed | Extract speed | Create, s | Extract, s | Create peak, MiB | Extract peak, MiB | Run |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| Balanced | `silesia` | 56,994,804 | 57,018,761 | +0.04% | 1.01 | 1.00 | 7.02 -> 6.97 | 0.88 -> 0.87 | 472 -> 481 (1.02) | 332 -> 330 (0.99) | [52959743755](https://github.com/mkduncan/Packer/actions/runs/52959743755) |
| Balanced | `enwik8` | 30,884,547 | 30,884,547 | +0 B | 1.03 | 0.99 | 2.76 -> 2.69 | 0.17 -> 0.17 | 378 -> 366 (0.97) | 138 -> 136 (0.99) | [52959749860](https://github.com/mkduncan/Packer/actions/runs/52959749860) |
| Balanced | `logs` | 7,129,825 | 7,129,825 | +0 B | 1.01 | 0.99 | 0.75 -> 0.74 | 0.07 -> 0.08 | 110 -> 109 (0.99) | 50 -> 48 (0.96) | [52959749860](https://github.com/mkduncan/Packer/actions/runs/52959749860) |
| Balanced | `binaries` | 26,617,371 | 26,617,371 | +0 B | 0.98 | 1.00 | 1.09 -> 1.11 | 0.13 -> 0.13 | 239 -> 237 (0.99) | 116 -> 114 (0.98) | [52959752790](https://github.com/mkduncan/Packer/actions/runs/52959752790) |
| Balanced | `docs-office` | 12,473,350 | 12,473,350 | +0 B | 0.99 | 0.98 | 2.46 -> 2.49 | 0.32 -> 0.32 | 250 -> 248 (0.99) | 61 -> 54 (0.89) | [52959746791](https://github.com/mkduncan/Packer/actions/runs/52959746791) |
| Balanced | `sources` | 7,461,195 | 7,461,195 | +0 B | 1.00 | 0.98 | 1.95 -> 1.94 | 0.16 -> 0.17 | 180 -> 174 (0.97) | 91 -> 90 (0.99) | [52959746791](https://github.com/mkduncan/Packer/actions/runs/52959746791) |
| Balanced | `public-text` | 819,815 | 819,815 | +0 B | 1.02 | 1.02 | 0.13 -> 0.12 | 0.02 -> 0.02 | 42 -> 40 (0.95) | 23 -> 23 (1.00) | [52959749860](https://github.com/mkduncan/Packer/actions/runs/52959749860) |
| Balanced | `mixed` | 9,891,672 | 9,891,680 | +8 B | 1.00 | 1.02 | 1.14 -> 1.14 | 0.18 -> 0.17 | 158 -> 158 (1.00) | 72 -> 70 (0.97) | [52959746791](https://github.com/mkduncan/Packer/actions/runs/52959746791) |
| Balanced | `wav-cc0` | 16,738,040 | 16,738,040 | +0 B | 1.00 | 1.00 | 1.67 -> 1.67 | 0.16 -> 0.16 | 84 -> 83 (0.99) | 58 -> 56 (0.97) | [52959752790](https://github.com/mkduncan/Packer/actions/runs/52959752790) |
| Balanced | `gif-docs` | 19,193,873 | 19,193,871 | -2 B | 0.99 | 0.99 | 5.99 -> 6.04 | 0.81 -> 0.82 | 330 -> 333 (1.01) | 240 -> 237 (0.99) | [52959755764](https://github.com/mkduncan/Packer/actions/runs/52959755764) |
| Balanced | `base64-text` | 18,939,827 | 18,939,831 | +4 B | 1.00 | 1.00 | 21.18 -> 21.14 | 2.25 -> 2.24 | 448 -> 448 (1.00) | 403 -> 400 (0.99) | [52959755764](https://github.com/mkduncan/Packer/actions/runs/52959755764) |
| Balanced | `tables` | 11,848,299 | 11,877,286 | +0.24% | 1.02 | 0.99 | 1.52 -> 1.49 | 0.23 -> 0.24 | 237 -> 283 (1.19) | 113 -> 107 (0.95) | [52959755764](https://github.com/mkduncan/Packer/actions/runs/52959755764) |
| Balanced | `two-releases` | 13,922,646 | 13,922,670 | +24 B | 1.00 | 1.03 | 3.74 -> 3.72 | 0.29 -> 0.28 | 233 -> 275 (1.18) | 114 -> 113 (0.99) | [52959752790](https://github.com/mkduncan/Packer/actions/runs/52959752790) |
| Balanced | `two-releases-large` | 28,013,650 | 28,085,863 | +0.26% | 1.00 | 1.01 | 19.59 -> 19.56 | 1.48 -> 1.47 | 391 -> 407 (1.04) | 259 -> 268 (1.03) | [52963650179](https://github.com/mkduncan/Packer/actions/runs/52963650179) |
| Maximum | `silesia` | 43,157,947 | 43,131,419 | -0.06% | 1.01 | 0.97 | 184.88 -> 183.61 | 3.17 -> 3.26 | 1264 -> 1287 (1.02) | 549 -> 546 (0.99) | [52959743755](https://github.com/mkduncan/Packer/actions/runs/52959743755) |
| Maximum | `enwik8` | 21,630,360 | 21,630,360 | +0 B | 1.00 | 1.00 | 19.08 -> 19.01 | 2.71 -> 2.71 | 733 -> 731 (1.00) | 342 -> 340 (0.99) | [52959749860](https://github.com/mkduncan/Packer/actions/runs/52959749860) |
| Maximum | `logs` | 4,599,479 | 4,599,479 | +0 B | 1.00 | 0.99 | 7.23 -> 7.25 | 2.06 -> 2.09 | 263 -> 261 (0.99) | 110 -> 108 (0.98) | [52959749860](https://github.com/mkduncan/Packer/actions/runs/52959749860) |
| Maximum | `binaries` | 14,801,259 | 14,801,259 | +0 B | 1.00 | 1.00 | 56.61 -> 56.64 | 0.68 -> 0.68 | 913 -> 925 (1.01) | 179 -> 177 (0.99) | [52959752790](https://github.com/mkduncan/Packer/actions/runs/52959752790) |
| Maximum | `docs-office` | 11,365,599 | 11,365,599 | +0 B | 1.04 | 1.01 | 56.74 -> 54.64 | 0.37 -> 0.36 | 547 -> 544 (0.99) | 81 -> 80 (0.99) | [52959746791](https://github.com/mkduncan/Packer/actions/runs/52959746791) |
| Maximum | `sources` | 6,274,452 | 6,274,452 | +0 B | 1.01 | 1.01 | 58.55 -> 58.18 | 0.29 -> 0.29 | 542 -> 526 (0.97) | 145 -> 143 (0.99) | [52959746791](https://github.com/mkduncan/Packer/actions/runs/52959746791) |
| Maximum | `public-text` | 706,185 | 706,185 | +0 B | 1.00 | 1.00 | 2.40 -> 2.40 | 0.17 -> 0.17 | 78 -> 77 (0.99) | 28 -> 26 (0.93) | [52959749860](https://github.com/mkduncan/Packer/actions/runs/52959749860) |
| Maximum | `mixed` | 7,786,114 | 7,786,114 | +0 B | 0.98 | 1.02 | 20.59 -> 21.10 | 0.64 -> 0.63 | 454 -> 466 (1.03) | 103 -> 101 (0.98) | [52959746791](https://github.com/mkduncan/Packer/actions/runs/52959746791) |
| Maximum | `wav-cc0` | 16,738,068 | 16,228,926 | -3.04% | 0.52 | 0.49 | 1.68 -> 3.20 | 0.16 -> 0.32 | 88 -> 142 (1.61) | 58 -> 59 (1.02) | [52959752790](https://github.com/mkduncan/Packer/actions/runs/52959752790) |
| Maximum | `gif-docs` | 16,488,687 | 16,488,689 | +2 B | 1.00 | 0.98 | 61.02 -> 60.96 | 3.33 -> 3.40 | 953 -> 948 (0.99) | 425 -> 436 (1.03) | [52959755764](https://github.com/mkduncan/Packer/actions/runs/52959755764) |
| Maximum | `base64-text` | 15,881,249 | 15,881,249 | +0 B | 1.00 | 1.00 | 166.18 -> 166.68 | 8.40 -> 8.36 | 1088 -> 1095 (1.01) | 436 -> 435 (1.00) | [52959755764](https://github.com/mkduncan/Packer/actions/runs/52959755764) |
| Maximum | `tables` | 9,043,729 | 8,819,685 | -2.48% | 1.67 | 2.02 | 78.32 -> 46.91 | 1.07 -> 0.53 | 419 -> 678 (1.62) | 172 -> 194 (1.13) | [52959755764](https://github.com/mkduncan/Packer/actions/runs/52959755764) |
| Maximum | `two-releases` | 12,449,157 | 12,444,453 | -0.04% | 1.01 | 1.00 | 74.88 -> 73.89 | 0.37 -> 0.37 | 860 -> 873 (1.02) | 184 -> 182 (0.99) | [52959752790](https://github.com/mkduncan/Packer/actions/runs/52959752790) |
| Maximum | `two-releases-large` | 23,564,651 | 23,533,236 | -0.13% | 1.25 | 0.97 | 240.00 -> 191.40 | 3.29 -> 3.41 | 1178 -> 1245 (1.06) | 366 -> 387 (1.06) | [52963650179](https://github.com/mkduncan/Packer/actions/runs/52963650179) |
