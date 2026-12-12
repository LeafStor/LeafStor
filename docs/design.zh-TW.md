# LeafStor 系統設計與第一筆 PUT

[回到首頁](../README.zh-TW.md) · [英文架構規格](architecture.md) · [完整欄位定義](format.md)

這份導讀用同一組物件說明第一版的選擇。詳細格式、錯誤處理與驗收條件以各章英文規格為準。下面的數字是設計範例，尚未實測。

## 從磁碟到管理介面

整套系統分成三條路徑，第一版可以放在同一個程序裡。每個部分都有自己的資料和責任，未來可以分開測試與演進。

| 路徑 | 分工 | 最重要的約束 |
| --- | --- | --- |
| 資料讀寫 | Object Service → Block Volume → Storage Pool → 單碟或 RAID → 裝置 | Object 只保存 Volume LBA。Block 層決定磁碟與實體位置。 |
| 系統管理 | Web UI 或 CLI → 管理 API → 可復原的任務與設定 | 核對權限、裝置身分和設定版本後才能改動，重新啟動後能辨認已完成的步驟。 |
| 監控 | 本機健康狀態和計數器 → Prometheus → 告警與歷史圖表 | 區分能否服務、剩餘保護和資料新鮮度。監控斷線時顯示未知。 |

[M1](first-milestone.md) 先做一個固定對應的 Volume、一顆專用測試裝置、一個本地操作入口。寫入 4,097 Bytes，等兩次 Flush 完成，重啟後逐一比對資料。故障注入使用映像檔，驗收還要有單一 Block Device 的讀寫紀錄。M1 每個 Bucket 只需要一張根葉節點，物件上限 1 MiB。下文的跨頁查詢、Extent Tree 和並行讀取屬於 M2。

## 哪一層負責定址和保護

M1 暫定在實體成員前方保留 4 MiB，讓未來的裝置標籤和磁碟群組資訊有獨立空間。物件的 LBA 0 從成員的第 1024 個 4 KiB 區塊開始。Leaf 裡的 LBA 8192 經過對應後，實際讀取成員區塊 9216。這段轉換只發生在 Block 層。

Storage Pool 管理哪些範圍已經分配給 Volume。Object 層只管自己的 Volume 內哪些區塊還能使用。刪除一筆資料後，Volume 內的可用空間可能增加，採用完整預配置的 Pool 仍然保留原本分配給它的容量。

後續第一個保護提案是雙碟 RAID 1，兩份寫入都完成持久化才回報成功。當一顆故障，若能確認另一份具有權威性，先允許唯讀，暫停寫入。若無法判斷哪份才可信，停止供應資料，不能單看哪一份 Object Superblock 的世代較高。換碟時要檢查裝置身分，逐段複製、驗證及保存進度。完整的成員切換與故障復原規格仍待驗證。

管理者透過 Web UI 可以看到受影響的 Volume、磁碟保護狀態和換碟進度。操作會送進管理 API，背景任務不依賴瀏覽器保持連線。即使 Prometheus 暫時無法取得指標，本機仍須能判斷是否可寫。詳見 [Block 層](block-storage.md)、[管理與監控](management.md) 和[跨層測試](system-verification.md)。

## 第一層先找 Bucket

Volume 的 LBA 0 和 1 各保留一份 Superblock。引擎開啟時會檢查兩份記錄，從有效的提交世代（generation）找出目前的 Bucket Catalog。每個 LBA 代表 4 KiB。Catalog 用一張 16 KiB Page 存放最多 128 組 Bucket 名稱、Bucket ID 與 B+ Tree Root LBA，依名稱排序後做二分搜尋。第一版沒有另一張常駐記憶體的全域 Object Mapping Table。

每次 GET 或 LIST 開始時，讀者都會取得當下的 Root 並登記自己仍在使用這個世代。寫入者可以發布新的 Root。只要舊讀者還有 I/O 在進行，回收流程就得保留它能讀到的區塊。

## 第二層保存 Key，第三層才找資料

假設有兩筆 4 KiB 的物件。兩筆的名稱在同一張 Leaf Page 裡，內容分別存放在兩個不同位置。

| 資訊 | 第一筆 | 第二筆 |
| --- | --- | --- |
| 完整 Key | `photo/2026/a.jpg` | `photo/2026/b.jpg` |
| Page 共用 Prefix | `photo/2026/` | 同一份 11 Bytes |
| 每筆 Suffix | `a.jpg` | `b.jpg` |
| Cell 在 Page 內的起點 | 16315 | 16246 |
| Payload 起始 LBA | 8192 | 32768 |

每張葉節點前面是 128 Bytes 的 Header，接著放共用前綴和排序過的 Slot。每個 Slot 用 4 Bytes 表示 Cell 的位置與長度。每筆 Cell 包括 64 Bytes 固定欄位和可變長度的 Suffix，從頁尾反向配置。這樣就能從同一張 Page 取出原始名稱、大小、修改時間、識別標記與資料位置。

當另一筆 `photo/2025/z.jpg` 加進來，三筆的共用部分縮短成 `photo/202`。舊記錄的 Suffix 會變長。分頁前必須按新的 Prefix 重算每筆長度，即使新增的 Key 很短也可能把整頁撐滿。完整位移可對照[逐位元組範例](format.md#worked-leaf-at-lba-100)。

小物件如果能連續配置，Leaf 直接指向一段 Extent。每段最多 1 MiB。較大或不連續的物件，再用依物件內 Offset 排序的 Extent Tree 找到對應的 LBA。這讓查找 Key 和讀取某段內容可以分開最佳化。

## LIST 為什麼不用掃完整個 Bucket

`Prefix=photo/2026/` 會先找到第一筆大於或等於這串 Bytes 的 Key，再沿著排序結果往後走。走到下一張葉節點時，Cursor 會沿著本次查詢保留的父節點路徑前進。寫入者分裂其他頁面，不會讓這個讀者順著過期的 Next Pointer 走錯世代。

如果使用者查 `Prefix=photo/` 並指定 `Delimiter=/`，兩張照片會合併回傳一次 `photo/2026/`。因為 `/` 的 Byte 是 0x2f，下一個值是字元 `0` 的 0x30，可以直接跳到第一筆大於或等於 `photo/20260` 的 Key。這個字串若剛好是真實物件，必須保留。分頁時也要記住這個邊界是「包含」，一般物件的續查位置則是「嚴格大於」。

每次 LIST 呼叫只保證自己讀到同一個世代。下一次帶 Cursor 查詢時可能已經有新的寫入。詳見[七筆 Key 的分頁範例](operations.md#example-with-a-folder-marker-and-an-adjacent-key)。

## 覆寫途中斷電會怎樣

1. PUT 先保留可用區塊，寫新內容、受影響的索引頁及新的 Catalog。舊資料繼續有效。
2. 等待第一次 Volume Flush 完成後，才能寫入另一份 Superblock。
3. 等待第二次 Flush 完成，再切換記憶體裡的 Root，最後才回覆成功。
4. 如果斷電發生在第二次 Flush 完成後、回覆前，使用者可能沒收到成功訊息，資料卻已經提交。這時必須把請求結果視為未確認。
5. 重啟時先確認 Block 層的成員與 Volume 映射可信，接著才檢查兩份 Superblock 與可到達的 Metadata。回收時必須同時保護兩份有效 Root 和仍在使用舊世代的讀者。最新 Superblock 的校驗正確、但它指向的資料結構損壞時，停止可寫復原，避免無聲退回舊狀態。

這套推論依賴裝置正確落實 Flush、兩份 Superblock 的寫入故障彼此隔離，以及校驗能偵測所討論的破損。完整條件與例外請看[復原規格](recovery.md)。

## 記憶體和寫入成本

Metadata 有固定容量的 Cache，冷頁按需讀取。已經持久化而且沒有使用者的乾淨頁面可以直接釋放，無須再寫一份到 Swap。尚未提交的頁面使用獨立的寫入緩衝。大範圍 LIST 另用小型緩衝池，降低它把常用索引擠出記憶體的機會。

以 10 億筆 Key、每張 Leaf 平均 128 筆、Internal Page 平均 80 個 Child 估算，常駐最上面三層需要約 19.34 MiB，冷查詢還要讀兩張索引頁。這只算樹的頁面。100 TiB Volume 的 4 KiB Block 如果每個用一個 Bit 記錄配置狀態，光 Bitmap 就需要 3.125 GiB。

另一個代價是寫入放大。在這棵五層樹上，覆寫 4 KiB 物件可能需要五張索引頁、一張 Catalog、一份 Superblock 和資料本身，共 104 KiB。這筆估算能否接受，要靠[對照實驗](evaluation.md)判斷。最先要驗證的是覆寫、斷電和回收期間資料能否保持正確。
