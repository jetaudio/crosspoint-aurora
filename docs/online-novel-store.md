# Online Novel Store — bản thiết kế

Trạng thái: **thiết kế, chưa có code**. Tài liệu này là hợp đồng giữa hai phía:

- **Server** (nơi có database truyện): phần phải xây trước. Mục 3 đến mục 8 là
  đặc tả đầy đủ cho phía server.
- **Firmware** (CrossPoint, nhánh `aurora`): mục 9 mô tả cách máy đọc dùng API,
  để phía server hiểu vì sao hợp đồng có hình dạng như vậy.

Nếu bạn là người (hoặc agent) triển khai server: đọc mục 1 và 2 để nắm bối
cảnh, làm theo mục 3 đến mục 8, tự kiểm tra bằng mục 10, và trả lời các câu hỏi
ở mục 11 trước khi viết code.

## 1. Mục tiêu

Máy đọc sách e-ink chạy CrossPoint có thêm tab **Store** trên màn hình Home:

1. Duyệt toàn bộ truyện trong database theo danh mục, hoặc tìm theo tên.
2. Bấm vào một truyện: hiện bìa, giới thiệu, số chương và nút **Đọc**.
3. Bấm **Đọc**: truyện mở trong trình đọc và xuất hiện trong Recent/Library
   như một cuốn EPUB.
4. Khi đọc, máy tự tải chương theo lô và tự nhận chương mới. Người đọc không
   phải quản lý file.

## 2. Phân chia trách nhiệm

| Việc | Phía |
|---|---|
| Lấy nội dung từ nguồn, làm sạch, dịch, lưu database | Server |
| Đánh số chương ổn định, theo dõi chương bị sửa | Server |
| Thu nhỏ và chuyển định dạng ảnh bìa | Server |
| Xuất chương thành XHTML đúng chuẩn | Server |
| Duyệt, tìm kiếm, trang chi tiết | Firmware, qua API |
| Dàn trang, phông chữ, vị trí đọc, đánh dấu | Firmware |
| Lưu chương đã tải, tải trước theo lô | Firmware |

Firmware không biết gì về trang nguồn. Mọi thứ phụ thuộc nguồn nằm ở server.

### Ràng buộc của thiết bị (lý do của nhiều quy định bên dưới)

- Vi điều khiển ESP32-C3, khoảng 380 KB RAM cho toàn bộ firmware. Một phiên
  TLS chiếm vài chục KB, và bắt tay TLS lặp lại làm phân mảnh bộ nhớ.
- Không có Wi-Fi nền. Máy chỉ bật Wi-Fi khi cần, tải xong thì tắt.
- Phản hồi lớn được ghi thẳng ra thẻ SD rồi đọc lại từng khối nhỏ. Phản hồi
  JSON nhỏ được phân tích trong RAM.
- Nội dung chương đi qua bộ phân tích XML (expat). XHTML sai cú pháp là hỏng
  cả chương.
- Bộ giải mã JPEG chỉ giải mã đầy đủ JPEG baseline. Không có WebP.
- Bàn phím trên máy khó gõ dấu tiếng Việt.

## 3. Quy định chung của API

- **Gốc**: `{base}/api/v1`. `{base}` do người dùng nhập trong Settings của máy,
  ví dụ `https://novel.example.com`.
- **Giao thức**: HTTP/1.1. Hỗ trợ HTTPS; cho phép HTTP khi chạy trong mạng nội
  bộ. Với HTTPS: TLS 1.2, chứng chỉ công khai hợp lệ kèm đủ chuỗi trung gian.
- **Xác thực**: tuỳ chọn. Nếu bật, máy gửi `Authorization: Bearer <khoá>`.
  Thiếu hoặc sai khoá: trả 401.
- **Mọi phản hồi phải có `Content-Length`.** Không dùng
  `Transfer-Encoding: chunked`.
- **Không nén** phản hồi (không gzip, không brotli) khi yêu cầu không có
  `Accept-Encoding`. Máy không gửi header này.
- **Giữ kết nối** (`Connection: keep-alive`), để nhiều yêu cầu dùng chung một
  phiên TLS.
- **Mã hoá chữ**: UTF-8, chuẩn hoá Unicode **NFC**, không có BOM.
- **Thời gian trả lời**: dưới 5 giây cho mọi yêu cầu. Việc lấy nội dung từ
  nguồn phải làm sẵn từ trước, không làm trong lúc máy chờ.
- **Chỉ đọc**: mọi endpoint là `GET`, không có trạng thái theo người dùng.
- **Lỗi**: mã HTTP phù hợp, thân là JSON:

  ```json
  {"error": "not_found", "message": "Không tìm thấy truyện"}
  ```

  `message` tối đa 120 byte, máy hiện nguyên văn cho người đọc.

  | Mã | `error` | Khi nào |
  |---|---|---|
  | 400 | `bad_request` | tham số sai kiểu hoặc ngoài giới hạn |
  | 401 | `unauthorized` | thiếu hoặc sai khoá |
  | 404 | `not_found` | không có truyện, chương, hoặc bìa |
  | 429 | `rate_limited` | quá nhiều yêu cầu |
  | 503 | `unavailable` | server đang bận hoặc bảo trì |

### Định danh

- **Mã truyện `id`**: chuỗi 1 đến 64 ký tự trong `[A-Za-z0-9_-]`. Không đổi
  trong suốt đời truyện. Máy dùng nó trong đường dẫn URL và tên thư mục.
- **Số chương `n`**: số nguyên, bắt đầu từ **1**, liên tục không có lỗ hổng,
  tối đa 32.000. Xem mục 6 về tính bất biến.

## 4. Các endpoint

### 4.1 `GET /info`

Thông tin server. Máy gọi một lần khi mở Store.

```json
{
  "api": 1,
  "name": "Kho truyện của tôi",
  "batch_max": 50,
  "toc_page_max": 2000
}
```

- `api`: phiên bản hợp đồng, hiện là `1`.
- `name`: tên hiện trên tiêu đề màn hình Store, tối đa 40 byte.
- `batch_max`: số chương tối đa trong một lô (mục 4.7).
- `toc_page_max`: số dòng mục lục tối đa trong một phản hồi (mục 4.6).

### 4.2 `GET /lists`

Các danh mục để duyệt.

```json
{
  "lists": [
    {"id": "latest", "title": "Mới cập nhật"},
    {"id": "completed", "title": "Đã hoàn thành"},
    {"id": "genre-tien-hiep", "title": "Tiên hiệp"}
  ]
}
```

- Tối đa 32 danh mục. Toàn bộ phản hồi dưới 8 KB.
- `id` theo cùng bộ ký tự với mã truyện. `title` tối đa 60 byte.
- Thứ tự trong mảng là thứ tự hiển thị.
- Nên có ít nhất: mới cập nhật, đã hoàn thành, và mỗi thể loại một danh mục.

### 4.3 `GET /novels`

Một trang truyện, dùng cho cả duyệt danh mục và tìm kiếm.

| Tham số | Kiểu | Ý nghĩa |
|---|---|---|
| `list` | chuỗi | mã danh mục; bỏ trống nghĩa là tất cả truyện |
| `q` | chuỗi | từ khoá tìm kiếm; khi có `q` thì bỏ qua `list` |
| `offset` | số, mặc định 0 | số truyện bỏ qua |
| `limit` | số, mặc định 10, tối đa 16 | số truyện trả về |

```json
{
  "items": [
    {
      "id": "thanh-son",
      "title": "Thanh Sơn",
      "author": "Hội Thuyết Thoại Đích Trửu Tử",
      "chapters": 1234,
      "status": "ongoing"
    }
  ],
  "has_more": true
}
```

- `status`: một trong `ongoing`, `completed`, `paused`.
- `has_more`: còn truyện sau trang này hay không.
- Mỗi mục **chỉ có năm trường trên**. Không kèm giới thiệu hay bìa, để một
  trang 16 truyện nằm dưới 8 KB.
- Thứ tự ổn định giữa các trang (ví dụ theo thời gian cập nhật rồi theo `id`),
  để phân trang không lặp hoặc sót truyện.
- **Tìm kiếm không phân biệt dấu và hoa thường**: `q=thanh son` phải khớp
  "Thanh Sơn". Tìm trong tên truyện và tên tác giả. Lý do: bàn phím trên máy
  khó gõ dấu.
- Không có kết quả: trả `{"items": [], "has_more": false}` với mã 200.

### 4.4 `GET /novels/{id}`

Chi tiết một truyện, cho trang có bìa và nút Đọc.

```json
{
  "id": "thanh-son",
  "title": "Thanh Sơn",
  "author": "Hội Thuyết Thoại Đích Trửu Tử",
  "status": "ongoing",
  "chapters": 1234,
  "updated": 1795862400,
  "genres": ["Tiên hiệp", "Huyền huyễn"],
  "intro": "Đoạn giới thiệu thứ nhất.\nĐoạn giới thiệu thứ hai.",
  "has_cover": true
}
```

- `updated`: thời điểm thêm hoặc sửa chương gần nhất, giây Unix (UTC).
- `genres`: tối đa 8 mục.
- `intro`: **văn bản thuần**, mỗi đoạn cách nhau bằng `\n`, không có thẻ HTML.
  Tối đa 6 KB; dài hơn thì cắt ở ranh giới đoạn.
- `has_cover`: có ảnh ở endpoint 4.5 hay không.
- Toàn bộ phản hồi dưới 12 KB.

### 4.5 `GET /novels/{id}/cover.jpg`

Ảnh bìa đã xử lý sẵn cho màn hình e-ink.

| Tham số | Kiểu | Ý nghĩa |
|---|---|---|
| `w` | số, mặc định 300, từ 60 đến 600 | chiều rộng tối đa tính bằng điểm ảnh |

Yêu cầu với ảnh trả về:

- `Content-Type: image/jpeg`.
- **JPEG baseline, không progressive.**
- Thang xám 8 bit, hoặc YCbCr lấy mẫu 4:2:0. Không dùng CMYK.
- Rộng tối đa `w` điểm ảnh, giữ nguyên tỉ lệ, không phóng to ảnh nhỏ hơn `w`.
- Bỏ toàn bộ siêu dữ liệu (EXIF, ICC, ảnh thu nhỏ nhúng).
- Kích thước file dưới 80 KB; giảm chất lượng nếu cần.
- Nguồn là WebP, PNG, AVIF hay GIF đều phải chuyển về dạng trên.
- Không có bìa: trả 404.
- Nên lưu đệm kết quả theo `(id, w)`.

### 4.6 `GET /novels/{id}/toc`

Mục lục, dạng văn bản mỗi chương một dòng. Không dùng JSON, vì một truyện
vài nghìn chương sẽ không phân tích nổi trong RAM của máy.

| Tham số | Kiểu | Ý nghĩa |
|---|---|---|
| `from` | số, mặc định 1 | số chương đầu tiên cần lấy |
| `limit` | số, mặc định và tối đa là `toc_page_max` | số dòng tối đa |

`Content-Type: text/plain; charset=utf-8`. Mỗi dòng kết thúc bằng `\n` (LF,
không có CR):

```
#TOC 1 1234 1795862400
1	14820	3	Chương 1: Thiếu niên trên núi
2	15102	1	Chương 2: Vào thành
3	0	0	Chương 3: Gặp gỡ
```

- **Dòng đầu**: `#TOC <phiên bản định dạng> <tổng số chương> <updated>`, các
  phần cách nhau bằng một dấu cách. Tổng số chương và `updated` trùng với
  endpoint 4.4.
- **Các dòng sau**, bốn cột cách nhau bằng một ký tự TAB:
  1. `n`: số chương.
  2. `bytes`: số byte chính xác của tài liệu XHTML mà endpoint 4.7 và 4.8 trả
     cho chương này. Ghi `0` nếu chưa có nội dung.
  3. `rev`: số phiên bản nội dung của chương (mục 6). Ghi `0` nếu chưa có nội
     dung.
  4. `title`: tên chương, tối đa 200 byte, không chứa TAB hay xuống dòng.
- Các dòng theo thứ tự `n` tăng dần, liên tục, bắt đầu đúng từ `from`.
- `from` lớn hơn tổng số chương: trả đúng một dòng `#TOC ...` với mã 200. Máy
  dùng cách này để hỏi "có chương mới không".
- Phản hồi dừng ở `limit` dòng; máy gọi tiếp với `from` mới để lấy phần còn lại.

### 4.7 `GET /novels/{id}/chapters`

Một lô chương trong một phản hồi, để chỉ tốn một lần bắt tay TLS.

| Tham số | Kiểu | Ý nghĩa |
|---|---|---|
| `from` | số, bắt buộc | số chương đầu tiên |
| `count` | số, mặc định 20, tối đa `batch_max` | số chương mong muốn |

`Content-Type: application/octet-stream`. Thân là chuỗi các khung nối tiếp:

```
#CH <n> <bytes> <rev>\n
<đúng <bytes> byte của tài liệu XHTML>\n
#CH <n+1> <bytes> <rev>\n
<đúng <bytes> byte>\n
#END <tổng số chương>\n
```

- Dòng tiêu đề khung là ASCII, các phần cách nhau bằng một dấu cách, kết thúc
  bằng `\n`.
- Sau tiêu đề là **đúng `<bytes>` byte** nội dung, rồi một byte `\n`. Máy đọc
  theo số byte, không tìm dấu phân cách trong nội dung.
- `<bytes>` và `<rev>` trùng với mục lục ở 4.6.
- Phản hồi luôn kết thúc bằng dòng `#END <tổng số chương hiện tại>`.
- Các khung theo thứ tự `n` tăng dần, liên tục, bắt đầu đúng từ `from`.
- Server **được trả ít chương hơn `count`** khi gặp một trong các điều kiện:
  hết truyện, gặp chương chưa có nội dung, hoặc tổng thân vượt 1 MB. Máy sẽ
  gọi tiếp từ chương kế sau chương cuối đã nhận.
- `from` lớn hơn tổng số chương, hoặc chương `from` chưa có nội dung: trả mã
  200 với thân chỉ gồm dòng `#END ...`.
- `Content-Length` vẫn bắt buộc, nên server dựng xong cả thân rồi mới gửi.

### 4.8 `GET /novels/{id}/chapters/{n}`

Một chương riêng lẻ, chủ yếu để gỡ lỗi và để máy tải lại một chương bị sửa.

- `Content-Type: application/xhtml+xml; charset=utf-8`.
- Thân giống hệt từng byte với nội dung khung tương ứng ở 4.7.
- Header `X-Chapter-Rev: <rev>`.
- Chương không tồn tại hoặc chưa có nội dung: 404.

### 4.9 `GET /updates`

Kiểm tra chương mới cho nhiều truyện trong một yêu cầu, dùng để hiện số chương
chưa đọc trên kệ.

| Tham số | Kiểu | Ý nghĩa |
|---|---|---|
| `ids` | chuỗi | các mã truyện cách nhau bằng dấu phẩy, tối đa 32 mã |

```json
{
  "items": [
    {"id": "thanh-son", "chapters": 1240, "updated": 1795948800}
  ]
}
```

Mã không tồn tại thì bỏ qua, không báo lỗi.

## 5. Định dạng nội dung chương

Mỗi chương là một tài liệu XHTML hoàn chỉnh, **đúng cú pháp XML**:

```xml
<?xml version="1.0" encoding="utf-8"?>
<!DOCTYPE html>
<html>
<head><title>Chương 12: Vào thành</title></head>
<body>
<h2>Chương 12: Vào thành</h2>
<p>Đoạn văn thứ nhất.</p>
<p>Đoạn văn thứ hai có <i>chữ nghiêng</i> và <b>chữ đậm</b>.</p>
</body>
</html>
```

Quy định:

- **Thẻ được phép**: `html`, `head`, `title`, `body`, `h2`, `p`, `br`, `hr`,
  `i`, `em`, `b`, `strong`. Mọi thẻ khác phải bỏ đi, giữ lại phần chữ bên trong.
- **Không có** thuộc tính (`class`, `style`, `id`), ảnh, liên kết, bảng, script,
  CSS, hay chú thích HTML.
- Mọi thẻ đóng mở đúng cặp. Thẻ rỗng viết dạng `<br />`, `<hr />`.
- **Thoát ký tự**: `&` thành `&amp;`, `<` thành `&lt;`, `>` thành `&gt;`. Không
  dùng thực thể có tên nào khác (`&nbsp;`, `&mdash;`, ...): viết thẳng ký tự
  Unicode.
- Bỏ các ký tự điều khiển không hợp lệ trong XML 1.0 (dưới U+0020, trừ TAB, LF,
  CR).
- Đúng một `<h2>` ở đầu, mang tên chương trùng với cột `title` của mục lục.
- Mỗi đoạn văn một thẻ `<p>`. Không dùng `<br />` để ngắt đoạn. Bỏ đoạn rỗng.
- Bỏ quảng cáo, chữ ký nhóm dịch chèn giữa chương, dòng "đọc truyện tại ...",
  và ký tự rác chống sao chép của trang nguồn.
- Chuẩn hoá NFC. Dấu cách không ngắt (U+00A0) đổi thành dấu cách thường.
- Một chương tối đa 256 KB. Chương dài hơn thì tách thành nhiều chương ngay
  khi nhập vào database, không tách khi phục vụ.

Số `bytes` trong mục lục và trong khung lô là số byte của đúng tài liệu này,
tính từ `<?xml` đến hết `</html>` (kèm `\n` cuối nếu tài liệu có).

## 6. Tính bất biến của dữ liệu

Máy lưu vị trí đọc và các trang đã dàn theo **số chương**. Vì vậy:

1. **Số chương không bao giờ đổi.** Chương 57 hôm nay mãi là chương 57.
2. **Chỉ nối thêm ở cuối.** Không chèn chương vào giữa, không xoá chương,
   không sắp xếp lại.
3. **Chương cần xoá**: giữ nguyên số, thay nội dung bằng một chương ngắn ghi
   "Chương này đã bị gỡ", và tăng `rev`.
4. **Chương chèn muộn** (ví dụ ngoại truyện nằm giữa mạch truyện): nối vào
   cuối, hoặc gộp vào chương liền trước và tăng `rev` của chương đó.
5. **Tổng số chương chỉ tăng**, không bao giờ giảm.
6. **`rev` của một chương** bắt đầu từ 1 khi có nội dung, tăng thêm 1 mỗi lần
   các byte của tài liệu XHTML thay đổi. Sửa một dấu phẩy cũng tăng `rev`. Máy
   so `rev` để biết phải tải lại và dàn trang lại chương nào.
7. **`bytes` và `rev` nhất quán** giữa mục lục (4.6), lô chương (4.7) và chương
   lẻ (4.8) tại mọi thời điểm.
8. **`updated` của truyện** đổi mỗi khi có chương mới hoặc có `rev` tăng.

Nếu nguồn đánh số lộn xộn, trùng, hoặc nhảy số, server tự gán `n` liên tục theo
thứ tự đọc và giữ bảng ánh xạ riêng. Tên chương gốc vẫn nằm trong `title`.

## 7. Hiệu năng và giới hạn

| Phản hồi | Giới hạn |
|---|---|
| `/info`, `/lists` | dưới 8 KB |
| `/novels` (một trang) | dưới 8 KB |
| `/novels/{id}` | dưới 12 KB |
| `/novels/{id}/cover.jpg` | dưới 80 KB |
| `/novels/{id}/toc` (một trang) | dưới 256 KB |
| `/novels/{id}/chapters` (một lô) | dưới 1,2 MB |

- Mọi yêu cầu trả lời dưới 5 giây, kể cả tìm kiếm trên toàn bộ database.
- Nên có chỉ mục tìm kiếm không dấu dựng sẵn.
- Nên lưu sẵn tài liệu XHTML của từng chương cùng `bytes` và `rev`, không dựng
  lại mỗi lần phục vụ. Như vậy `bytes` trong mục lục luôn khớp.

## 8. Việc server tự quyết

Hợp đồng không quy định các điểm sau; chọn theo database và hạ tầng sẵn có:

- Ngôn ngữ, framework, cách triển khai.
- Lược đồ database, miễn là giữ được các bất biến ở mục 6.
- Cách sinh mã truyện `id`, miễn là ổn định và đúng bộ ký tự.
- Danh sách danh mục cụ thể.
- Cách lấy và cập nhật nội dung từ nguồn.
- Giới hạn tần suất. Lưu ý một lần mở truyện mới, máy gọi liên tiếp khoảng năm
  yêu cầu.

## 9. Phía firmware (để hiểu máy dùng API thế nào)

### Luồng

1. **Mở tab Store**: bật Wi-Fi, gọi `/info` và `/lists`.
2. **Chọn danh mục hoặc tìm kiếm**: gọi `/novels`, mỗi trang khoảng 8 đến 10
   truyện.
3. **Bấm vào truyện**: gọi `/novels/{id}` rồi `/novels/{id}/cover.jpg`.
4. **Bấm Đọc**:
   - tạo file `/Novels/<Tên truyện>.wnov`;
   - gọi `/novels/{id}/toc` nhiều lần cho đến khi đủ mục lục;
   - gọi `/novels/{id}/chapters?from=1&count=20`;
   - dựng bộ đệm mục lục và mở trình đọc.
5. **Đang đọc**: khi còn dưới 3 chương đã tải phía trước, đến ranh giới chương
   máy bật Wi-Fi, gọi `/toc?from=<chương cuối đã biết + 1>` và
   `/chapters?from=<chương đầu tiên chưa tải>`, rồi tắt Wi-Fi.
6. **Cuối truyện**: gọi `/toc?from=<tổng + 1>` để hỏi chương mới.
7. **Kệ sách**: khi Wi-Fi đang bật vì lý do khác, gọi `/updates` cho các truyện
   đang đọc.

### File `.wnov`

Một truyện trên máy là một file JSON nhỏ. Sự tồn tại của file này làm truyện
xuất hiện trong Recent và Library như mọi cuốn sách khác.

```json
{
  "v": 1,
  "server": "https://novel.example.com",
  "id": "thanh-son",
  "title": "Thanh Sơn",
  "author": "Hội Thuyết Thoại Đích Trửu Tử"
}
```

Chương đã tải, mục lục và vị trí đọc nằm trong thư mục đệm của cuốn sách, như
với EPUB. Xoá file `.wnov` là bỏ truyện khỏi máy.

### Các phần firmware sẽ thêm

| Phần | Vị trí dự kiến |
|---|---|
| Tab Store trên thanh tab Home | `src/activities/util/HomeTabBar.*` |
| Màn hình Store (duyệt, tìm kiếm, chi tiết) | activity mới, kế thừa `CatalogActivity`, dùng `DetailsActivity` |
| Nguồn truyện cho trình đọc | `lib/Novel` mới, rẽ nhánh trong `lib/Epub/Epub.cpp` như `lib/Txt` |
| Tải chương thiếu, tải trước, hỏi chương mới | `src/activities/reader/EpubReaderActivity.cpp` |
| Nhận đuôi `.wnov` trong chỉ mục Library | `lib/LibraryIndex` |
| Địa chỉ và khoá server | Settings |

Chưa kiểm tra: thanh tab Aurora có đủ chỗ cho năm tab trên màn hình X4 hay
không, và khối lượng sửa trong `LibraryBuilder`.

## 10. Tự kiểm tra phía server

Thay `$B` bằng `{base}/api/v1` và `$ID` bằng một mã truyện có thật.

```sh
# Mọi phản hồi có Content-Length, không chunked, không nén
curl -sD - -o /dev/null "$B/novels?limit=5" | grep -iE "content-length|transfer-encoding|content-encoding"

# Tìm không dấu
curl -s "$B/novels?q=thanh+son"

# Chi tiết và bìa: phải là JPEG baseline
curl -s "$B/novels/$ID"
curl -s -o cover.jpg "$B/novels/$ID/cover.jpg?w=300"
file cover.jpg          # mong đợi: "baseline", không phải "progressive"

# Mục lục: dòng đầu #TOC, các cột cách nhau bằng TAB, n liên tục
curl -s "$B/novels/$ID/toc?from=1&limit=5" | cat -A | head

# Hỏi chương mới: chỉ một dòng #TOC
curl -s "$B/novels/$ID/toc?from=999999"

# Chương lẻ phải là XML đúng cú pháp
curl -s "$B/novels/$ID/chapters/1" | xmllint --noout -

# Số byte của chương lẻ khớp cột bytes trong mục lục
curl -s "$B/novels/$ID/chapters/1" | wc -c

# Lô chương: kết thúc bằng #END
curl -s "$B/novels/$ID/chapters?from=1&count=3" | tail -c 40
```

Tiêu chí nghiệm thu:

1. Mọi endpoint ở mục 4 trả đúng định dạng và nằm trong giới hạn ở mục 7.
2. Mọi chương qua được `xmllint --noout` và chỉ chứa các thẻ ở mục 5.
3. Với mọi chương có nội dung: `bytes` trong mục lục bằng số byte của chương
   lẻ, và nội dung khung trong lô giống chương lẻ từng byte.
4. Tách được một lô 50 chương thành từng chương chỉ bằng cách đọc theo số byte
   trong tiêu đề khung.
5. Sửa nội dung một chương làm `rev` của nó tăng và `updated` của truyện đổi;
   các chương khác giữ nguyên `n`, `bytes`, `rev`.
6. Thêm chương mới làm tổng số chương tăng; không có `n` cũ nào đổi.
7. Tìm `q` không dấu trả về truyện có tên mang dấu tương ứng.
8. Ảnh bìa là JPEG baseline, rộng không quá `w`, dưới 80 KB.

## 11. Câu hỏi cần phía server trả lời trước khi code

1. Database hiện có bao nhiêu truyện và bao nhiêu chương? Truyện dài nhất bao
   nhiêu chương?
2. Nội dung chương đang lưu ở dạng gì (HTML thô, văn bản thuần, Markdown)? Đã
   làm sạch đến mức nào?
3. Đã có số thứ tự chương ổn định chưa? Có truyện nào từng bị chèn, xoá hoặc
   đánh số lại chương không?
4. Có theo dõi được việc một chương bị sửa nội dung không? Nếu chưa, cần thêm
   gì để có `rev`?
5. Ảnh bìa lưu ở đâu, định dạng gì, tỉ lệ bao nhiêu truyện có bìa?
6. Đã có thể loại và trạng thái (đang ra, hoàn thành) cho từng truyện chưa?
7. Server có địa chỉ công khai với HTTPS không, hay chỉ truy cập trong mạng
   nội bộ?
8. Có điểm nào trong hợp đồng này khó đáp ứng với dữ liệu hiện có không? Nêu
   cụ thể và đề xuất thay đổi; hợp đồng còn sửa được vì firmware chưa viết.

## 12. Thứ tự triển khai

1. **Server**: các endpoint ở mục 4, qua được mục 10.
2. **Firmware, trình đọc**: `lib/Novel` và file `.wnov`, thử với chương chép
   tay vào thẻ, chưa cần mạng.
3. **Firmware, mạng trong trình đọc**: tải chương thiếu, tải trước theo lô, hỏi
   chương mới.
4. **Firmware, Store**: tab, duyệt, tìm kiếm, trang chi tiết, nút Đọc.
5. **Hoàn thiện**: chỉ mục Library, số chương chưa đọc trên kệ, tự xoá chương
   đã đọc.
