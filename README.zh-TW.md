# LeafStor

[English](README.md) · [繁中設計導讀](docs/design.zh-TW.md) · [架構設計](docs/architecture.md) · [磁碟格式](docs/format.md) · [參與貢獻](CONTRIBUTING.md)

**LeafStor 是一套從底層 Block I/O 到上層管理介面的開源儲存系統計畫。**

我想從底層自己寫 Block Storage，管理磁碟、Storage Pool 和 Volume，加入 RAID 保護，再讓 Object Service 直接使用這套儲存空間。當一顆磁碟故障，管理者應該能從同一套系統看出哪些 Volume 受影響、資料還有幾份可用副本，並追蹤換碟、重建和驗證進度。

**第一個里程碑很單純。** 把一筆 Object 寫進一個 Block Device，重新啟動程式，再把每一個 Byte 正確讀回來。[M1 規格](docs/first-milestone.md)列出了驗收條件。

> **目前在設計階段。** Repo 已有規格與驗證計畫。儲存服務、RAID、監控和 Web 管理介面都還沒有實作，也沒有實測效能數據。

## 為什麼想做這個專案

我的技術背景以 Block Storage 為主，涵蓋分散式儲存、All Flash Array 和 SSD Firmware。最近研究 Object Storage 時，有個問題一直讓我很在意。

收到一筆 PUT 時，Object Storage 已經知道 Key、資料大小，也知道新版本應該在什麼時候讓人讀到。為什麼還要把 Key 轉成檔案路徑，再交給底下的 Filesystem 管一次？我想試著自己掌握定址、空間配置和斷電復原，看看能省下哪些開銷，又得付出什麼代價。

用 AI 做開發，有時候就像自己養了一個小團隊。有多餘的 AI token 時，我就拿來繼續開發 LeafStor。

如果你也對這些問題有興趣，歡迎一起做。一個能推翻設計的反例，可能就幫大家省下一整個月。專案還在起步，很多規矩都還沒定好，所以更需要每個人先替自己的貢獻把關。送出前請逐行看過、驗證自己的說法，也要能解釋哪些地方可能出錯。這點對我自己也一樣。

## 整套系統如何分工

```mermaid
flowchart TD
    O["Object 服務"] --> V["Block Volume"]
    V --> P["Storage Pool"]
    P --> R["單碟或 RAID 群組"]
    R --> D["實體 Block Device"]
    U["Web 管理介面與 CLI"] --> A["管理 API 與任務排程"]
    A --> V
    A --> R
    O -.-> H["健康狀態與指標"]
    R -.-> H
    H --> A
    M["Prometheus"] -->|收集| H
```

第一個 Volume 固定對應一顆裝置。未來可由 Storage Pool 把相同的 Volume 位址映射到有保護的磁碟群組。更換成員磁碟時，Object 服務可以保留原本的 Key 和 Volume LBA。即使 GET 還能成功，管理介面仍要明確告知使用者資料保護已經降級。

## LeafStor 的由來與 Path 的存放方式

LeafStor 的 **Leaf** 取自 B+ Tree 的葉節點，**Stor** 是 Storage 的縮寫。葉節點保存物件名稱及 Volume 內的邏輯區塊位址（LBA）。若同一頁有 `photo/2026/a.jpg` 和 `photo/2026/b.jpg`，只需要保存一次 `photo/2026/`，每筆再各自保存 `a.jpg` 和 `b.jpg`。兩份資料在 SSD 上可以相距幾萬個 Block。

下表涵蓋 M1 和 M2 預計支援的操作。

| 操作 | 設計上如何處理 |
| --- | --- |
| GET `photo/2026/b.jpg` | 找到完整 Key，從 LBA 32768 讀取對應的 Extent。 |
| LIST `photo/2026/` | 找到第一個大於或等於 Prefix 的 Key，依序讀取符合條件的記錄。回傳欄位都在葉節點內。 |
| LIST `photo/`，指定分隔符號 `/` | 回傳一次 `photo/2026/`，接著直接跳過整組物件。 |
| 覆寫 `a.jpg` | 先寫新資料及受影響的索引頁，再一次切換根節點。先前已開始的 GET 可以繼續讀舊資料。 |

Object 子系統採用 16 KiB Metadata Page、4 KiB 邏輯區塊和 Copy-on-Write。M2 再加入容量有上限的 Metadata Cache。小物件寫入時，沿路複製索引頁的成本可能比省下來的 Filesystem 成本更高。這是我最想先量清楚的事。

## 從哪裡開始讀

| 想了解的問題 | 文件 |
| --- | --- |
| 整套系統的分工與邊界 | [系統架構](docs/architecture.md) |
| 最早要做到什麼，怎樣算通過 | [單一裝置的驗收條件](docs/first-milestone.md) |
| Volume 如何映射到實體磁碟，換碟如何保護資料 | [Block Storage 與 RAID 提案](docs/block-storage.md) |
| 怎麼操作、監控及追蹤重建進度 | [管理 API、Prometheus 與 Web UI](docs/management.md) |
| 如何從 Bucket 找到 Volume LBA | [Object 子系統](docs/object-store.md) |
| Path 的原始字串如何放進一張 Page | [磁碟格式與逐位元組範例](docs/format.md) |
| GET、PUT、DELETE、Prefix LIST 與跨頁查詢 | [操作流程](docs/operations.md) |
| 斷電後如何復原，何時能重用舊區塊 | [提交、復原與空間回收](docs/recovery.md) |
| 記憶體估算與如何設計對照實驗 | [效能評估](docs/evaluation.md) |
| 為何選 B+ Tree，放棄了哪些替代方案 | [設計決策](docs/decisions/README.md) |
| 怎麼證明設計有問題，下一步做什麼 | [Object 案例](docs/verification.md)、[系統案例](docs/system-verification.md) 和 [開發路線](ROADMAP.md) |

## 一起參與

歡迎從一個小反例開始。試著找出 Prefix 查詢的邊界問題、鏡像磁碟 Flush 失敗的情境，或是換碟前裝置清單已經過期的風險。歡迎用中文或英文[提出 Issue 或 PR](CONTRIBUTING.md)。請勿上傳機密資料或真實磁碟映像。

所有變更都需要審查。為了保護大家的時間，維護者可以關閉垃圾訊息、未經自我檢查的大量修改，或限制騷擾及刻意繞過審查的行為。詳見[行為準則](CODE_OF_CONDUCT.md)與[安全性政策](SECURITY.md)。

## 授權

Copyright 2026 LeafStor contributors。本專案採用 [Apache License 2.0](LICENSE)，另見 [NOTICE](NOTICE)。
