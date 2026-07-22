#!/bin/bash

# Random Write Test (direct I/O, iodepth 32)
#sudo fio --name=ran_write_test \
#    --ioengine=libaio \
#    --rw=randwrite \
#    --bs=4k \
#    --numjobs=1 \
#    --size=10G \
#    --direct=1 \
#    --iodepth=32 \
#    --filename=/mnt/f2fs/testfile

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

# Random Read Test (direct I/O, iodepth 32)
sudo fio --name=ran_read_test \
    --ioengine=libaio \
    --rw=randread \
    --bs=4k \
    --numjobs=1 \
    --size=20G \
    --direct=1 \
    --iodepth=32 \
    --filename=/mnt/f2fs/testfile

sudo umount /mnt/f2fs
