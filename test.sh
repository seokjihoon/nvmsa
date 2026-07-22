make clean
make
sudo rmmod nvmev.ko
sudo insmod ./nvmev.ko \memmap_start=64G \memmap_size=64G   \cpus=7,8
#sudo mkfs.ext4 /dev/nvme1n1
sudo mkfs.f2fs -f -t 1 /dev/nvme1n1
sudo mkdir -p /mnt/f2fs
sudo mount -t f2fs -o discard /dev/nvme1n1 /mnt/f2fs

