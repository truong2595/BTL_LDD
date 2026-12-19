# sbpipe

Module character device Linux phát triển từ `Lab5/simplebuf/simplebuf.c`.
Mỗi minor có một ring buffer FIFO, một mutex, một hàng đợi đọc và một hàng
đợi ghi. Dung lượng mặc định là 4096 byte và có thể đặt khi nạp module.

## Nền tảng

Dùng máy ảo Ubuntu x86-64 với kernel 7.0, ít nhất hai vCPU, `devtmpfs` hoặc udev,
headers trùng `uname -r`, GCC, make, công cụ module và `timeout`. Các lệnh dưới
đây chạy trong guest. Kbuild cần đường dẫn mã nguồn không có dấu cách.

```sh
uname -r
nproc
make CC=x86_64-linux-gnu-gcc
sudo sh ./run-tests.sh /tmp/sbpipe-local
```

Chọn `CC` khớp trình biên dịch dùng để build kernel. Nếu headers ở vị trí khác,
truyền thêm `KDIR=/duong/dan/headers`. Thêm `LDFLAGS=-static` nếu cần chạy
chương trình test trong initramfs chỉ có BusyBox tĩnh.

`make` biên dịch `sbpipe.ko`, chương trình kiểm thử và biến thể kiểm thử
`.negative/sbpipe.ko`. Biến thể chỉ dùng trong phép thử T17. Khi buffer rỗng và
còn writer, phép thử làm cho reader đợi tối đa 1,25 giây trong lúc giữ mutex.
Thời hạn hữu hạn cho phép test kết thúc và gỡ module sau khi xác nhận lỗi.

Để thử module chính bằng tay trong guest sạch:

```sh
sudo insmod ./sbpipe.ko capacity=4096
ls -l /dev/sbpipe0 /dev/sbpipe1
sudo sh -c 'printf hello >/dev/sbpipe0; cat /dev/sbpipe0'
sudo rmmod sbpipe
```

Chọn `capacity >= 64` để mọi lần ghi nguyên tử tối đa 64 byte đều có thể hoàn
tất. Khi đầy, tác vụ ghi chờ có chỗ trống. Các lần ghi dài hơn 64 byte có thể
trả kết quả ghi một phần. `poll()` phản ánh dữ liệu và chỗ trống. Một sự kiện
`POLLOUT` có thể tương ứng với ít hơn 64 byte trống.

## Kết quả kiểm thử

`run-tests.sh` nạp module từ trạng thái sạch cho từng ca hoặc nhóm ca, tự gỡ module
sau mỗi test, và trả mã `0` khi mọi điều kiện đạt. Bộ test đọc `/proc/<pid>/syscall`
để xác nhận tiến trình kiểm thử đã đi vào syscall cần chặn. Chạy bằng root trong
guest để đọc được `/proc/<pid>/syscall` và `/dev/kmsg`.

| Tệp | Nội dung |
|---|---|
| `results/tests.log` | Kết quả từng test, thống kê 4 luồng ghi, 4 luồng đọc và kết quả của phép thử lỗi |
| `results/dmesg.log` | Toàn bộ đầu ra `dmesg` tại cuối lần chạy |
| `results/dmesg-test.log` | Các dòng `dmesg` từ mốc bắt đầu đến mốc kết thúc |
| `results/negative.log` | Đầu ra nguyên gốc của T02 trên biến thể kiểm thử |

T08 kiểm tra `EINTR` tại user space với signal handler không bật `SA_RESTART`.
Trong module, `wait_event_interruptible()` trả `-ERESTARTSYS`, kernel xử lý việc
khởi động lại syscall hoặc chuyển lỗi cho user space.

T13 kiểm tra record 64 byte theo mã luồng, số thứ tự và mẫu dữ liệu. Các reader
dùng bitmap atomics để kiểm tra trùng lặp mà không cần khoá các lần `read()` ở
user space. T17 đạt khi T02 kết thúc với lỗi chờ đã định trước trên biến thể lỗi.

## Kiểm thử bổ sung

T13 chạy hai tiến trình đồng thời, mỗi tiến trình có bốn luồng ghi và bốn luồng
đọc trên một thiết bị trong ít nhất 60 giây. Bộ kiểm tra của kênh 1 áp dụng XOR
0xA5 vào byte cuối khi gửi và khôi phục khi nhận. Nhờ đó, một bản ghi hợp lệ
của kênh 0 đi sang kênh 1 cũng bị phát hiện. Thống kê từng kênh được lưu trong
`node0.log` và `node1.log`. Cả hai tệp cũng được ghép vào `tests.log`.

T19–T21 chạy riêng trên mỗi kênh ở 97, 257 và 1021 byte. Các giá trị này
không chia hết cho 64. T19 so sánh 4096 thao tác với hàng đợi tuyến tính
và kiểm tra poll sau mỗi thao tác. T20 cho hai tiến trình cùng chờ một
byte rồi kiểm tra EOF ở tiến trình còn lại. T21 kiểm tra thời điểm EOF
khi nhân bản tệp ghi bằng dup. Sau mỗi nhóm, script gỡ module và kiểm tra
việc thu hồi tài nguyên. Để chạy riêng một ca trên thiết bị trống, sau khi
nạp module với một dung lượng nêu trên, dùng lệnh sau với quyền root.

```sh
SBPIPE_NODE=1 ./tests/sbpipe_test T19
```

T14 kiểm tra thời hạn và trạng thái debug_locks nếu nhân cung cấp
/proc/lockdep_stats. Sau khi đọc hoặc ghi, driver kiểm tra giới hạn và quan
hệ giữa các chỉ số. Với lockdep, driver còn kiểm tra việc giữ mutex tại điểm
cập nhật và nhả mutex trước khi chờ. T15 đọc phần nhật ký giữa hai mốc của
lượt chạy. Các dòng lỗi có chủ đích trong T11, T17 và T18 không phải lỗi
ngoài dự kiến.

## Đối chiếu kết quả

Tệp `results/tests.log` ghi kết quả 21/21 trên Ubuntu.
Tệp `results/dmesg.log` cùng lần chạy giữ đủ 658 dòng, với các UUID của ổ đĩa ảo được che.
Log nguyên bản của cả hai môi trường nằm trong gói minh chứng đi kèm báo cáo.
Dùng thư mục khác khi chạy lại để tránh thay đổi bản tham chiếu trong cây Git. Công cụ
Python 3 chỉ kiểm tra log đã lưu, độc lập với script chạy thử.

```sh
python3 tests/review.py /duong/dan/Minh_chung/ubuntu
sudo sh ./run-tests.sh /tmp/sbpipe-local
python3 tests/review.py /tmp/sbpipe-local
```

Cấu hình kernel dùng để kiểm tra khóa nằm tại `diagnostics/kernel.config`.
Mã nguồn nhân là gói Ubuntu linux-source-7.0.0 phiên bản 7.0.0-44.44.
Trong cây mã nguồn nhân 7.0.14 đã giải nén, dùng cấu hình này làm .config,
chạy `make olddefconfig` rồi `make -j6 bzImage modules`. Trong thư mục driver
sạch, chạy `make KDIR=/duong/dan/toi/cay-nhan CC=gcc LDFLAGS=-static`.
Dùng kernel và cả hai module cùng bản dựng trong QEMU x86-64, 4 vCPU, 1 GiB
RAM, initramfs BusyBox có /proc, /sys, devtmpfs và /dev/kmsg. Chạy script
như trên với quyền root. Đây là lần chẩn đoán bổ sung, tách khỏi máy ảo
Ubuntu 4 vCPU, 2 GiB dùng để kiểm thử chính. Tệp `debug/lockdep.log`
được lấy sau T13 và T19–T21. Không suy ra rằng mọi lịch thực thi đều an toàn
chỉ từ kết quả kiểm tra động.
