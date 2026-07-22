<div align="center">

# LeaST on NVMeVirt

Learned Sector Translation for Skipped Physical Page Address

This repository contains an implementation of LeaST, developed by porting the original LearnedFTL to the NVMeVirt SSD emulator and extending it with a bad-page-aware address translation mechanism.

</div>

---

# 📌 Overview

This repository presents LeaST, a modified implementation of LearnedFTL
running on the NVMeVirt SSD emulator.

The project began by porting the original LearnedFTL implementation to the
NVMeVirt firmware environment. Based on this implementation, the address
translation mechanism was redesigned to develop LeaST, enabling robust
logical-to-physical address translation in the presence of bad pages.

This repository serves as a research platform for implementing, evaluating,
and extending learned Flash Translation Layers using NVMeVirt.

---

# 🎯 Project Workflow

```text
Original LearnedFTL
        │
        ▼
Ported to NVMeVirt
        │
        ▼
Modified LearnedFTL
        │
        ▼
Implemented LeaST
        │
        ▼
Performance Evaluation
        │
        ▼
fio Benchmark
```

---

# ✨ Main Contributions

- Ported the original LearnedFTL implementation to the NVMeVirt SSD emulator.
- Integrated LearnedFTL into the NVMeVirt firmware I/O path.
- Modified the original LearnedFTL implementation to develop LeaST.
- Implemented a bad-page-aware learned address translation mechanism.
- Built a research platform for evaluating learned FTLs using NVMeVirt.
- Evaluated functionality and performance using fio workloads.

---

# 🏗️ System Architecture

```text
                  +----------------------+
                  |         fio          |
                  +----------+-----------+
                             |
                     Linux NVMe Driver
                             |
                  +----------+-----------+
                  |       NVMeVirt       |
                  +----------+-----------+
                             |
                         LeaST FTL
                             |
             Learned Address Translation
                             |
                  NAND Flash Emulator
```
---

# 🚀 Getting Started

## Requirements

- Ubuntu 22.04 or later
- Linux Kernel 6.8 or later
- GCC
- Make
- fio

## Clone

```bash
git clone https://github.com/seokjihoon/LeaST.git
```

## Build

```bash
make
```
---

# 🙏 Acknowledgements

- LearnedFTL
- NVMeVirt
- Open-source storage systems community

---
