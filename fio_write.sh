#!/bin/bash

# Seq Write Test (direct I/O, iodepth 1)
sudo fio --name=seq_write_test \
    --ioengine=libaio \
    --rw=write \
    --bs=512k \
    --numjobs=1 \
    --size=20G \
    --direct=1 \
    --iodepth=1 \
    --filename=/mnt/f2fs/testfile

sudo umount /mnt/f2fs
