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
sudo sh ./run-tests.sh results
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

`run-tests.sh` nạp module từ trạng thái sạch cho từng trường hợp, tự gỡ module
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
