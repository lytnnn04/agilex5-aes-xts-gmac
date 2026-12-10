# AES-XTS/GMAC trên Agilex 5 SoC

Đây là mã nguồn đồ án mã hóa và xác thực dữ liệu lưu trữ trên kit **DE25-Nano**. Khi ghi một sector, FPGA mã hóa dữ liệu bằng AES-128-XTS và tính thẻ GMAC 128 bit. Khi đọc, FPGA giải mã và đối chiếu thẻ kỳ vọng. Driver Linux chuyển lỗi xác thực về Linux Crypto API nếu dữ liệu hoặc thẻ đã thay đổi.

Trong cấu hình đĩa thử, mỗi sector có 4 KiB. HPS cấu hình khóa, IV, chiều xử lý và đọc trạng thái qua Avalon-MM. Hai kênh mSGDMA chuyển dữ liệu qua Avalon-ST theo đường sau:

```text
SDRAM nguồn → mSGDMA TX → AES-XTS/GMAC → mSGDMA RX → SDRAM đích
```

Đường ống AES-XTS nhận một khối 128 bit mỗi chu kỳ khi hai đầu luồng sẵn sàng. Nhánh GHASH gom từng cặp khối để theo kịp nhịp dữ liệu. Ở chế độ tích hợp với dm-crypt, số sector và IV tham gia tính thẻ cùng với bản mã. Việc ghi lại cùng sector dưới cùng khóa cần có chiến lược bảo đảm nonce GMAC duy nhất trước khi dùng thiết kế để bảo vệ dữ liệu thực tế.

## Bắt đầu từ đâu?

| Đường dẫn | Nội dung |
|---|---|
| [GHRD/custom_ip/XTS](GHRD/custom_ip/XTS/) | Chín tệp RTL của lõi. Bắt đầu với `aes_xts_top_module.v` để theo dõi thanh ghi điều khiển, khối tiền xử lý, đường ống AES và nhánh GHASH. |
| [GHRD](GHRD/) | Project Quartus của kit. `golden_top.qpf` mở project, `golden_top.qsf` cấu hình chip và chân, `golden_top.v` là mô-đun đỉnh. `aes_xts_hw.tcl` mô tả IP cho Platform Designer. |
| [GHRD/qsys_top.qsys](GHRD/qsys_top.qsys) | Sơ đồ hệ thống nối HPS, IP mật mã và hai DMA. Cấu hình IP và các hệ con nằm trong `ip/`, `hps_subsys/`, `peripheral_subsys/` và `jtag_subsys/`. |
| [XTS_TEST](XTS_TEST/) | Môi trường Questa độc lập với kit. `rtl/` chứa RTL dùng cho mô phỏng, `tb/tb_aes_xts_top.v` là testbench tự đối chiếu, `simulation/questa/` có cấu hình dạng sóng. Khi sửa lõi, cần đồng bộ RTL ở đây với bản dùng trong GHRD. |
| [GHRD/drv](GHRD/drv/) | Hai driver Linux: `aes_drv.c` đăng ký `xts(aes)` và `xtsgmac(aes)`, còn `altera-msgdma.c` điều khiển DMA. Thư mục cũng chứa mã nguồn demo, script đo độ trễ và bài thử luồng dài. |
| [GHRD/openroad](GHRD/openroad/) | Cấu hình khảo sát triển khai ASIC với OpenROAD Flow Scripts trên Sky130 HD và Nangate45. |

## Chạy mô phỏng Questa

Cần Questa với giấy phép hoạt động. Từ thư mục gốc của bản clone, mở Questa tại `XTS_TEST`:

```sh
cd XTS_TEST
vsim
```

Trong cửa sổ **Transcript** của Questa, chạy các lệnh Tcl dưới đây. Các đường dẫn được tính từ `XTS_TEST`, nên có thể dùng trực tiếp sau khi clone trên máy khác.

```tcl
if {![file isdirectory work]} {vlib work}
vmap work work
vlog -sv {*}[lsort [glob rtl/*.v]] tb/tb_aes_xts_top.v
vsim -t 1ps -voptargs=+acc -onfinish stop work.tb_aes_xts_top
do simulation/questa/wave_xts_review.do
run -all
```

Testbench tự phát giao dịch thanh ghi và dữ liệu luồng, đối chiếu mã hóa/giải mã XTS, thẻ GMAC và phản ứng khi thẻ sai hoặc đầu ra tạm dừng. Có thể bỏ dòng `do simulation/questa/wave_xts_review.do` khi chỉ cần kết quả văn bản. Lượt chạy trên bản clone sạch cho kết quả:

```text
Stalled output cycles checked: 61
REGRESSION SUMMARY: 204 PASSED, 0 FAILED
[ALL TESTS PASSED: XTS vectors, GMAC/DM tags, integrity and backpressure]
```

Tùy chọn `+acc` giữ các tín hiệu nội bộ để xem dạng sóng. Questa có thể in cảnh báo `vopt-10908` về việc giảm tối ưu hóa khi dùng tùy chọn này.

## Build thiết kế FPGA bằng Quartus

Dùng **Quartus Prime Pro Edition 26.1** với gói hỗ trợ **Agilex 5** và giấy phép phù hợp. Project kit dùng chip `A5EB013BB23BE4SCS`, revision và mô-đun đỉnh đều là `golden_top`. Tệp mô tả IP AES yêu cầu Platform Designer 26.1.

1. Trong Quartus, chọn **File → Open Project** và mở [GHRD/golden_top.qpf](GHRD/golden_top.qpf).
2. Mở [GHRD/qsys_top.qsys](GHRD/qsys_top.qsys) bằng **Platform Designer**. Kiểm tra hệ thống nhận được IP `aes_xts`, hai kênh `dma0`, `dma1` và các hệ con. Nếu IP Catalog báo thiếu thành phần tùy chỉnh, bổ sung thư mục chứa mô tả IP tương ứng vào **IP Search Path**: `GHRD/` cho `aes_xts_hw.tcl` và `GHRD/custom_ip/f2sdram_adapter/` cho bộ chuyển tiếp SDRAM.
3. Chọn **Validate System**, xử lý các lỗi cấu hình nếu có, rồi chọn **Generate HDL** cho synthesis. Quay lại Quartus và chọn **Processing → Start Compilation**.
4. Khi biên dịch thành công, kiểm tra **Compilation Report** và tệp cấu hình `GHRD/output_files/golden_top.sof`. Xem **Fitter** để đọc tài nguyên và **Timing Analyzer** để kiểm tra setup/hold slack.

Sau khi đã sinh HDL, cũng có thể chạy bước biên dịch từ terminal có `quartus_sh` trong `PATH`. Chạy từ thư mục gốc của repo:

```sh
cd GHRD
quartus_sh --flow compile golden_top
```

Đã kiểm tra Quartus 26.1 mở được project từ bản clone sạch, nhận đúng revision, mô-đun đỉnh và mã chip. Lần kiểm tra README này chưa chạy toàn bộ quá trình tạo `.sof`. [Tài liệu lệnh biên dịch Quartus Prime Pro](https://www.intel.com/programmable/technical-pdfs/683432.pdf#page=9)
