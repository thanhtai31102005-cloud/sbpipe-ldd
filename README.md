# sbpipe - Pipe-like Character Device Driver

## Nền tảng
- Host / Build: WSL2 Ubuntu 26.04 (`gcc 12.5.0`), Linux kernel source `7.0.0`
- Guest (VM): Máy ảo Ubuntu 24.04 LTS (`x86_64`) chạy trên QEMU/KVM (`-enable-kvm -smp 2 -m 2048`), kernel **Linux `7.0.14-ldd`** (`CONFIG_SMP=y`, `CONFIG_PROVE_LOCKING=y`, `CONFIG_LOCKDEP=y`, `CONFIG_DEBUG_ATOMIC_SLEEP=y`, `CONFIG_DEBUG_MUTEXES=y`, `CONFIG_DEBUG_SPINLOCK=y`), **2 CPU**

## Cấu trúc thư mục
- `sbpipe.c`: Driver character device (`/dev/sbpipe0`, `/dev/sbpipe1`), ring buffer `capacity` (mặc định 4096), `stream_open()`, `mutex` + `read_wq`/`write_wq`, atomic write <= 64B, `O_NONBLOCK`, `-ERESTARTSYS`, `-EFAULT` không đổi buffer, `poll()`. Tương thích Linux 7.0 (cũng tương thích ngược 5.15+).
- `Makefile`: Biên dịch `sbpipe.ko`, `sbpipe_buggy.ko` (`BUGGY_NO_LOCK=1`), `test_sbpipe` (`-static -pthread`) và `make deploy` qua `scp`. Có thể ghi đè đường dẫn kernel bằng `make KDIR=/lib/modules/$(uname -r)/build`.
- `test_sbpipe.c`: Bộ kiểm thử C (`pthreads`) cho TC01–TC12 và stress test 4W+4R 60 giây (TC14).
- `run_tests.sh`: Script duy nhất nạp module, chạy toàn bộ test, kiểm tra `rmmod` (TC13) và quét `dmesg` (TC15), trả mã thoát `0` khi tất cả đạt.
- `test_pass.log`, `test_buggy.log`: Log chạy kiểm thử nguyên bản trên máy ảo Ubuntu x86-64, Linux `7.0.14-ldd` (2 CPU, bật đầy đủ kernel debug).

## Khởi động máy ảo Ubuntu (x86-64, Linux 7.0, 2 CPU)
```bash
qemu-system-x86_64 -enable-kvm -cpu host \
  -kernel ~/linux-7.0.0/arch/x86/boot/bzImage \
  -hda ~/rootfs-linux7.img -append "root=/dev/sda rw console=ttyS0" \
  -net nic -net user,hostfwd=tcp::2222-:22 -m 2048 -smp 2 -nographic
```

## Biên dịch và triển khai 
```bash
# Biên dịch (có thể truyền KDIR=/lib/modules/$(uname -r)/build nếu build trực tiếp trên máy ảo)
make all
make buggy
make deploy
```

## Chạy kiểm thử (bên trong QEMU, `nproc` = 2)
```bash
cd ~/sbpipe_project
chmod +x run_tests.sh test_sbpipe

# Bộ test đầy đủ (stress 60s)
sudo ./run_tests.sh 60 sbpipe.ko 2>&1 | tee test_pass.log

# Kiểm chứng phát hiện lỗi trên bản bỏ lock
sudo ./run_tests.sh 10 sbpipe_buggy.ko --stress-only 2>&1 | tee test_buggy.log
```
