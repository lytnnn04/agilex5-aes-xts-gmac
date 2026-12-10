# Demo mục 5.2.2 trên DE25-Nano

## Chạy qua USB Serial

1. Khởi động kit và đăng nhập đến dấu nhắc root trên HPS Linux. Ngắt tab COM26 trong MobaXterm để Windows mở được cổng.
2. Đặt PowerShell vào thư mục chứa gói, rồi chạy:

   ```powershell
   python .\demo_5_2_2.pyz --port COM26
   ```

   Máy Windows cần Python và pyserial. Nếu thiếu pyserial, dùng `python -m pip install pyserial`. Gói tự truyền chương trình và vector sang kit, kiểm tra SHA-256 rồi chạy. Kết quả in ra PowerShell. Cổng COM được nhả khi lệnh kết thúc.
3. Khi bảo vệ, có thể mở lại MobaXterm trên COM26 và gõ trực tiếp trên kit:

   ```sh
   python3 /root/demo_5_2_2.pyz
   ```

Nếu chép gói lên kit bằng USB hoặc SCP, chỉ cần chạy `python3 /duong/dan/demo_5_2_2.pyz` tại dấu nhắc root. Chương trình trên kit dùng thư viện chuẩn Python 3, hai driver FPGA đã khởi tạo và Linux AF_ALG. Phép thử thực hiện trong RAM, độc lập với ổ LUKS2.

## Trình bày kết quả

| Chạy riêng trên kit | Nơi xử lý | Kết quả cần chỉ trên màn hình |
|---|---|---|
| `python3 /root/demo_5_2_2.pyz xts` | FPGA, `xts-aes-fpga` | Vector 4, 5, 7 lần lượt khớp 512/512 byte khi mã hóa và khi giải mã. Mỗi lượt dùng bốn đoạn 128 byte. Chương trình kiểm tra trang vật lý ở đầu nhận. |
| `python3 /root/demo_5_2_2.pyz aead` | FPGA, `xts-gmac-aes-fpga` | Giải mã với thẻ tham chiếu rồi mã hóa lại. Hai dòng thẻ kit và Questa phải cùng bằng `f41bde8267254697194188b06d938b99`; bản mã cũng phải trùng. |
| `python3 /root/demo_5_2_2.pyz nist` | HPS, `gcm-aes-ce` | Thẻ CAVS Count=0 bằng `250327c674aaf477aef2675748cf6971`. Phần này minh họa GMAC với AAD và bản rõ rỗng. |

Chạy không có đối số để thực hiện cả ba mục theo thứ tự. Chương trình dừng tại phép kiểm tra đầu tiên bị lỗi và trả mã thoát khác 0. Nếu gặp `adjacent physical pages`, các trang Linux cấp trong lượt đó chưa đáp ứng điều kiện phân mảnh của thí nghiệm. Có thể chạy lại lệnh `xts` để cấp vùng đệm mới.

## Mã nguồn đã dùng để lấy số liệu

- `physical.py xts` và `vectors.json` thực hiện phép thử IEEE 1619. Dữ liệu tham chiếu lấy từ hai mảng `ptx_vector`, `ctx_vector` trong `XTS_TEST/tb/tb_aes_xts_top.v`.
- `vectors2.py aead` dùng dữ liệu và thẻ của `run_dm_crypt_aead_vector` trong cùng testbench.
- `nist.py` gọi đích danh triển khai GCM của HPS.
- `__main__.py` là phần bổ sung để truyền gói qua UART và chạy bản gốc của ba phép thử bằng một lệnh. Nếu đọc từ máy Windows, có thể mở tệp .pyz như một tệp ZIP.
