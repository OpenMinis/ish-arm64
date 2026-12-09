# ish-cli 支援 Linux arm64 / Linux x86-64 可行性分析（INV）

日期：2026-12-09　分支：`explore/linux-cli`（基於 macOS 線 `fix/lp-m-sync` 5e4bcd47）

---

## 0. 結論摘要

| 目標 | 推薦方案 | 估計工作量（1 人） | 最大風險 |
|---|---|---|---|
| **linux-arm64** | macOS 線直接編到 Linux。**第一版用直譯器**（已實測可用）；第二步把 Windows ARM64 spike 的 JIT 移植過來；KVM 放第三步，只做選配 | 直譯器版 ish-cli：**約 1 週**（含 MinisApp 端）。加 JIT：再 **1 週**。加 shadow window／fastmem：再 **1–2 週**。KVM：再 **2–3 週** | 雲主機與容器幾乎都**沒有 /dev/kvm**，所以 JIT 才是主力引擎；KVM 只惠及裸機。Linux 也沒有 Mach 那種「行程內 COW 複製」，shadow window 的 fork 要另外設計 |
| **linux-x86_64** | **改用 x86_64 guest**（Windows 線的 guest-x86_64＋xlat 翻譯器）。手機多帶一份約 4 MB 的 x86_64 Alpine rootfs | **3–5 週**：把 guest-x86_64／xjit／xlat 併入 macOS 線 1–2 週、Linux fastmem 1 週、手機端 rootfs 與平台選擇 2–3 天、測試 1 週。KVM 是之後的事，再 2 週 | 兩條線已分叉（macOS 線獨有 112 個 commit、Windows 線獨有 134 個），合併衝突集中在 memory／signal／task |
| arm64 guest 跑在 x86-64 宿主 | **不建議** | 只寫 arm64→x86-64 的 gadget 就要 **2–4 人月**（現有 aarch64 gadget 約 2.3 萬行組語，光 math.S 就有 1.6 萬行），而且只到直譯器等級 | 效能約原生的 1/50（直譯器等級），工程量與正確性風險都最高 |

**建置與交付**：已實測 Go c-archive 的 librclone **在 musl 下必崩**，靜態與動態連結都一樣：崩在 Go 執行期初始化的 `runtime.sysargs`，因為 musl 呼叫建構函式時不傳 argc/argv。**改用 glibc 全靜態連結**已實測可跑，ish＋librclone 剝除符號後約 45 MB（darwin 版是 49 MB）。

**PoC 已完成**（Linux arm64，OrbStack 容器，直譯器引擎）：
- boot → `uname -a`、fork＋exec、管線、`apk add python3`（經網路與 DNS）都正常。
- fakefs（meta.db＋data/）匯入與執行都正常。
- librclone 與 ish 一起連結後，glibc 動態版與全靜態版都能跑。
- 本機**沒有 /dev/kvm**，KVM 無法驗證。

---

## 1. 現有兩條線如何抽象宿主

### 1.1 總表

| 面向 | macOS 線（fix/lp-m-sync） | Windows 線（port/windows） | 對 Linux 的意義 |
|---|---|---|---|
| **執行引擎** | `kernel/hvf.c`：Hypervisor.framework，guest 在 EL0 原生執行，EL1 stub 用 `hvc` 把例外交還 ish。退路是 `asbestos/guest-arm64/jit.c`（翻譯器），最後是 gadget 直譯器 | x64 宿主：`platform/windows/whp.c` 加 `asbestos/guest-x86_64/vm.c`，只支援 **x86_64 guest**，系統呼叫走 mailbox 不離開 VM。翻譯器是 `guest-x86/xjit.c` 加 `guest-x86_64/xlat.c`。ARM64 宿主（spike/win-arm64）：arm64 guest 加 JIT，沒有 VM | 引擎介面 `hvf_run/hvf_kick/hvf_invalidate/...` 很窄，約 10 個函式，KVM 可以照抄介面 |
| **gadget（直譯器）** | `guest-arm64/gadgets-aarch64/*.S`：Mach-O 與 ELF 只差 `@PAGE` 寫法 | `guest-x86_64/gadgets-x86_64/*.S` | **arm64 guest 只有 aarch64 宿主版本**，x86-64 宿主沒有 |
| **記憶體映射** | `kernel/sba.c`：shadow window，用 `mach_vm_remap`、`mach_vm_copy`（fork 時的 COW）、`mach_vm_protect`。JIT 的程式碼區用 MAP_JIT 加 `pthread_jit_write_protect_np`，或 iOS 的雙重映射。`sys_icache_invalidate` | `platform/windows/mman.c`：`VirtualAlloc` 加 `MEM_WRITE_WATCH` 做 guest window，fork 時**只複製寫過的頁**。JIT 區是一個 pagefile section 映射兩次（寫、執行分開） | Linux 的 JIT 區用 `memfd_create` 映射兩次，或直接 RWX。icache 用 `__builtin___clear_cache`。**shadow window 的 fork COW 沒有直接等價物**，見 §3.3 |
| **功能開關** | `util/macopt.h`：`ISH_MAC_OPT`（只限 macOS＋aarch64）底下有 shadow window、HVF，**也有與平台無關的優化**：路徑元件快取（fs/path.c）、精確 TLB 失效（emu/tlb.c、kernel/memory.c）、只看程式碼頁（asbestos.c） | `FASTMEM` 限 `_WIN32 && GUEST_X86_64` | Linux 目前**全部拿不到**。第一步應該把巨集拆成「可攜」與「需要 VM 能力」兩部分 |
| **執行緒／訊號** | pthread。崩潰復原讀 Darwin 的 `mcontext->__ss` | winpthreads。訊號全部模擬（px 相容層） | Linux 原生 POSIX，最省事。崩潰復原要改讀 `uc_mcontext.regs/sp/pc`。**musl 預設執行緒堆疊只有 128 KB，會被 execve 的框架撐爆**（已修，見 §2） |
| **計時器** | `util/timer.c`（pthread），可攜 | 同一份，另修過 Windows 的睡眠問題 | 直接可用 |
| **fakefs** | `fs/fake.c` 加 sqlite（meta.db）。用了 `st_*timespec`、`F_GETPATH`，以及 iOS 的 `os/lock`、`dispatch`（已用 `__APPLE__` 包住） | 另有 `platform/windows/path.c`、`fcache.c` | 只差 stat 欄位名與 F_GETPATH（已修，見 §2）。**手機上傳的 rootfs zip（meta.db＋data/）在 Linux 可直接用**（已驗證） |
| **netfs／librclone** | `fs/netfs.c` 只看 host callback 表（`netfs_set_host_ops`），與平台無關。librclone 是 Go 的 c-archive，**macOS 線才有 netfs**，Windows 線沒有 | 無 netfs | `fs/netfs.c` 直接可用。librclone 需要 Linux 版的 c-archive，見 §5 |
| **網路** | `fs/sock.c`、`fs/netlink.c` 讀 `AF_LINK`／`sockaddr_dl`（BSD）。`fs/xnet.c`、`fs/netpolicy.c` 可攜 | `platform/windows/net.c` | Linux 的連結層位址是 `AF_PACKET`／`sockaddr_ll`（已修）。netlink 仍由 ish 自己模擬，不必轉發宿主的 netlink |
| **native offload** | `kernel/native_offload*.c`：依 exec 名稱攔截，交給行程內 handler。apple-*／minis-* 是 ish-cli 註冊的 handler。宿主執行檔 offload 用 posix_spawn | 同左，另有 serve 模式 | 依名稱攔截，**與 guest 架構無關**；posix_spawn 在 Linux 可用 |
| **ish-cli 本體** | `MinisApp/deps/ish-cli/ish_cli.c`：用了 libproc（`proc_pidinfo/proc_listpids`）、`task_info`、`sysctlbyname`、`hvf_describe/hvf_on`，日誌走 NSLog | （Windows 版另有 `kernel/serve.c`） | 見 §6.2，約 6 處要換成 /proc、sysinfo、uname 與 /dev/kvm 檢查 |

### 1.2 平台相關與可共用

- **可直接共用（已在 Linux 編過並執行）**：kernel/*（除了 hvf.c、sba.c）、fs/*、emu/*、asbestos 的 gen.c 與 gadgets-aarch64、util/*、netfs。
- **平台相關**：
  - 執行引擎（hvf.c 對應 kvm.c、whp.c）。
  - JIT 的可執行記憶體配置與 icache flush。
  - shadow window／fastmem 的位址空間操作（mach_vm_* 對應 mmap、memfd、mremap）。
  - 崩潰復原的 mcontext 版面。
  - 連結層位址（AF_LINK 對應 AF_PACKET）。
  - ish-cli 的行程與記憶體資訊查詢。

---

## 2. PoC 實測（Linux arm64，OrbStack，M4 Pro）

環境：OrbStack 的 Docker 容器（Linux 6.17，aarch64，`/dev/kvm` **不存在**），Alpine 3.21 與 Debian bookworm。rootfs 是 alpine-minirootfs-3.21.3-aarch64。

### 2.1 讓 libish 在 Linux 編過的最小修改（本分支已提交）

| 檔案 | 改動 | 原因 |
|---|---|---|
| `asbestos/gadgets-generic.h`、`guest-arm64/gadgets-aarch64/crypto.S` | 新增 `PAGE()`／`PAGEOFF()` 巨集（cherry-pick 自 spike/win-arm64 的 cdeac413） | ELF 不認 Mach-O 的 `@PAGE` |
| `fs/fake.c` | Linux 上把 `st_*timespec` 對應到 `st_*tim`；`F_GETPATH` 改用 `/proc/self/fd` | Darwin 專屬 API |
| `fs/netlink.c`、`fs/sock.c` | 新增 `AF_PACKET`／`sockaddr_ll` 分支，對應 BSD 的 `AF_LINK`／`sockaddr_dl`；Linux 沒有 `sin6_len` | 連結層位址 |
| `main.c` | execinfo（musl 沒有）、Darwin mcontext、`task_info`、`sysctl` 改用條件編譯；Linux 用 `/proc/self/statm` 與 `sysinfo` | CLI 的崩潰報告與記憶體回報 |
| `kernel/task.c` | guest 執行緒堆疊固定為 512 KB（Darwin 的預設值） | **musl 預設 128 KB，fork＋exec 時 execve 的框架溢位，崩在 generic_openat** |
| `kernel/calls.c`、`kernel/fork.c`、`fs/fake.c` | `static _Atomic(fnptr) x = NULL` 拿掉初始值 | glibc 的 NULL 用在 `_Atomic` 初始值時不被 clang 當常數 |
| `util/strl.h`（新增）、`fs/fake.c`、`fs/real.c` | glibc 2.38 以前沒有 strlcpy／strlcat，補上 inline 版 | glibc |

macOS 的 VM 與 JIT 兩種模式都重編並跑過 `uname`、fork＋exec、`/proc/ish/hvf`，沒有回歸。

### 2.2 執行結果

| 測試 | 結果 |
|---|---|
| `ish -r /rootfs /bin/uname -a` | `Linux … 4.20.69-ish … aarch64`（只有 musl 堆疊修正前 fork 會崩） |
| `sh -c '/bin/true; echo after'`、管線 `ls / \| wc -l`、`$(uname -m)`、for 迴圈 | 正常 |
| `apk add python3`（guest 經網路與 DNS 下載） | 12.5 s 完成 |
| fakefs：`fakefsify` 匯入 minirootfs → `ish -f`，`chmod 4755` 後 setuid 位元保留 | 正常 |
| ish＋librclone（glibc 動態，需 GLIBC_2.34）、ish＋librclone（glibc 全靜態） | 都能 boot 並執行指令 |
| ish＋librclone（musl 靜態或動態） | **崩潰**：`runtime.sysargs` |

### 2.3 效能參考（直譯器引擎）

| 負載 | Linux arm64 直譯器 | 同機原生（容器） | Mac 直譯器 | Mac JIT | Mac VM |
|---|---|---|---|---|---|
| `python3 -c pass` | 0.11 s | — | 0.118 s | 0.070 s | 0.019 s |
| Python 300 萬次迴圈 | 6.30 s | 0.11 s | 4.61 s | 0.534 s | 0.136 s |
| sh 20 萬次迴圈 | 8.95 s | — | 12.8 s | 1.006 s | 0.226 s |

Mac 欄位是本機（同一台 M4 Pro）稍早的量測。直譯器比原生慢約 57 倍，**拿來當第一版可以，長期一定要 JIT**：Mac 上的 JIT 比直譯器快約 9–13 倍。

---

## 3. Linux arm64（guest 與宿主同架構）

### 3.1 引擎選擇

1. **直譯器（gadget）**：已可用，零平台工作。適合先把 ish-cli 協定、netfs 和 offload 全部跑通。
2. **JIT（翻譯器）**：Windows ARM64 spike 已經把 jit.c 從 Apple 專屬改成可攜。
   - 40afc5f4：雙重映射、icache flush、meson 開關，約 100 行。
   - f8449352：在 guest 程式碼裡發生的宿主 fault 也能復原，約 85 行。
   - Linux 版做法相同：
     - 程式碼區：`memfd_create` 後映射兩次，一份 RW、一份 RX（W^X 分離，在 SELinux 擋 execmem 的主機上也能用）；退路是 `mmap(PROT_READ|WRITE|EXEC)`。
     - icache：`__builtin___clear_cache`，取代 `sys_icache_invalidate`。
     - 拿掉 `pthread_jit_write_protect_np`。
     - 崩潰復原改讀 Linux 的 `ucontext.uc_mcontext.{regs,sp,pc}`。
     - meson 的 `-Djit=true` 放行 linux＋aarch64。
   - 估計 3–5 天，含 AOT 家族比對的 fnmatch 與錄製時的位址表示。
3. **shadow window／fastmem**：這是 Mac 上 JIT 快的主因（開 fastmem 後 CoreMark 約為原生的 0.56 倍，6e80ba87）。Linux 的對應：
   - 窗口：一段大的 `mmap(PROT_NONE, MAP_NORESERVE)` 保留區，搭配 memfd 支撐別名視圖（fastmem 的 alias 視圖要能和主視圖共用頁）。
   - 取代 `mach_vm_remap`：`mmap(MAP_FIXED|MAP_SHARED)` 同一個 memfd，或 `mremap(MREMAP_DONTUNMAP)`（Linux 5.7 起）。
   - **fork 時的 COW（最大難點）**：Mach 可以在同一個行程內做 COW 複製（`mach_vm_copy`），Linux 不行。可選做法：
     - (a) fork 時複製已駐留或已寫過的頁：用 soft-dirty（`/proc/self/clear_refs` 加 `pagemap`）或 `mincore` 找出來。這正是 Windows 線的做法（write-watch）。
     - (b) 子行程先全部 PROT_NONE，第一次存取時在 fault 裡逐頁複製；ish 已經有 `sba_fault()` 這條 fault 路徑。
     - 建議先做 (a)，因為 Windows 已證明可行。shell 的 fork＋exec 會白複製一次，但 exec 前子行程通常只碰到很少的頁。
   - 估計 1–2 週。
4. **KVM（對應 hvf.c）**：可以照 HVF 的設計翻譯：guest 在 EL0 跑，EL1 stub 處理例外，ish 自己建 stage-1 頁表，每個位址空間一個 ASID，每個 guest 執行緒一個 vCPU。差異如下：

| HVF | KVM 對應 | 注意 |
|---|---|---|
| `hv_vm_create` / `hv_vm_map` | `KVM_CREATE_VM` / `KVM_SET_USER_MEMORY_REGION` | memslot 數量有上限，新核心是 32764；按 2 MB 或按資料物件建 slot 應該夠用（不確定，要量） |
| EL1 stub `hvc` → 退出 | arm64 KVM 自己處理 guest 的 HVC（SMCCC），**預設不會交給使用者態**。兩種做法：Linux 6.4 起的 `KVM_ARM_VM_SMCCC_FILTER` 把指定範圍的 HVC 轉成 `KVM_EXIT_HYPERCALL`；或讓 stub 寫一個沒有映射的 IPA，觸發 `KVM_EXIT_MMIO`（任何版本都可用，WHP 線的 I/O port 也是這個思路） | 建議用 MMIO 當底線，6.4 以上再走 SMCCC filter |
| `hv_vcpus_exit`（kick） | 對 vCPU 執行緒送訊號（`KVM_SET_SIGNAL_MASK`）或 `kvm_run->immediate_exit` | |
| `hv_vcpu_get/set_reg`、`sys_reg` | `KVM_GET/SET_ONE_REG` | 系統呼叫熱路徑上的暫存器搬移成本比 HVF 高；可比照 WHP 的 mailbox：stub 把引數寫進共享頁，只在必要時整組同步 |
| 16 KB 宿主頁（K16） | Linux arm64 多半是 4 KB，但 RHEL／Ampere 有 64 KB，Asahi 是 16 KB | 頁大小要在執行期讀取，不能寫死 |
| entitlement | `/dev/kvm` 的讀寫權限（通常要加入 kvm 群組） | `doctor` 要回報 |

   - 前置條件：shadow window（或改成「每個資料物件一個 memslot」，HVF 對窗口外的記憶體本來就這樣做）。
   - 估計 2–3 週，**加上要找到有 KVM 的測試機**。
   - 收益只在有 KVM 的機器上：Raspberry Pi 4/5（64 位元核心）、Ampere 工作站與裸機雲、Asahi。**AWS Graviton（非 metal）、GCP Axion、Azure Cobalt 的一般 VM 都沒有巢狀虛擬化**；容器預設也不會把 /dev/kvm 傳進來，OrbStack 就是如此。

### 3.2 沒有 /dev/kvm 時的退路

自動退回 JIT，再退回直譯器。HVF 也是這套邏輯：沒有 entitlement 或執行緒太多時跑 JIT。JIT 需要的只是能執行的匿名或 memfd 記憶體：Docker 預設的 seccomp 允許，PoC 也是在無特權容器裡跑的。唯一的例外是 SELinux 擋 execmem 的主機，此時要 memfd 雙重映射；如果連那都擋，就只能用直譯器。

### 3.3 Linux arm64 的建議路線

1. 直譯器版 ish-cli 先上：MinisApp 端改動見 §6.2。
2. 移植 JIT（照 Windows ARM64 spike）。
3. 把 `ISH_MAC_OPT` 拆成「可攜優化」與「需要 VM 能力」（SBA、HVF）兩部分，Linux 先拿到路徑快取與精確 TLB 失效。
4. shadow window／fastmem。
5. KVM（選配）。

---

## 4. Linux x86-64（宿主 x86-64）

### 4.1 現況

- asbestos **沒有** arm64→x86-64 的程式碼產生。`asbestos/guest-arm64/` 只有 `gadgets-aarch64`。在 x86_64 容器 `meson setup -Dguest_arch=arm64` 會直接報錯：`asbestos/guest-arm64/gadgets-x86_64/entry.S does not exist`。
- **port/windows 在 x64 宿主上跑的是 x86_64 guest**，也就是 x86_64 版的 Alpine rootfs：
  - `asbestos/guest-x86_64/`：gadgets-x86_64 直譯器、`xlat.c` 指令級翻譯器、`vm.c` 加 `platform/windows/whp.c` 組成的 WHP VM。
  - guest 與宿主同一套指令集，xlat 多半是重新編碼，旗標直接留在宿主的 EFLAGS。
  - 實測（memory 筆記）：
    - CoreMark：直譯器約 995、xjit 約 3093、xlat 約 2.04 萬（gcc 版），原生約 3.58 萬，所以 xlat 約為原生的 0.57 倍。
    - WHP VM 的運算與 Docker 持平。
    - 相容測試 232/232。
- xjit／xlat 在 meson 裡只要求 x86_64 宿主（`-Djit=true` 搭配 x86 家族的 guest），**沒有綁 Windows**。但 FASTMEM（xlat 的快速記憶體路徑）綁在 `_WIN32 && GUEST_X86_64`，vm.c／whp.c 也是 Windows 專屬。
- 在 amd64 容器（OrbStack 經 Rosetta）試編 port/windows 的 x86_64 guest，錯誤與 arm64 PoC 屬同一類：
  - fake.c 的 stat 欄位與 F_GETPATH、main.c 的 execinfo。
  - 另有 `fs/path.h` 少引入標頭、`kernel/memory.c` 的 `sig_atomic_t`、`tools/ptraceomatic.c`。
  - 估計 1–2 天能編過。

### 4.2 方案比較

| | A. x86_64 guest（推薦） | B. arm64 guest 加新的 x86-64 後端 | C. 其他（qemu-user 包 Linux arm64 版 ish-cli） |
|---|---|---|---|
| 效能 | xlat 約原生 0.5–0.6 倍；以後加 KVM 接近原生 | 直譯器約原生 1/50；要做到 JIT 等級得另寫翻譯器 | 雙層模擬，最差 |
| 工作量 | 3–5 週（§0）；KVM 再 2 週（whp.c 約 1.3k 行，WHP 與 KVM 的 API 形狀接近） | gadget 2–4 人月，翻譯器再加數月 | 小，但沒有意義 |
| 風險 | 合併兩條分叉的線；Linux fastmem 的 fork 複製（同 §3.1 第 3 點，Windows 已有解法） | NEON／FP 語意、NZCV 與 EFLAGS 的對應、長尾正確性 | 效能、維護 |
| 手機端影響 | 多帶一份 x86_64 rootfs zip（現有 arm64 版 4.0 MB）；deploy 依架構挑 rootfs | 無 | 無 |
| AOT | 不適用：AOT 映像是 arm64 JIT 的產物，x86_64 guest 用執行期翻譯 | 不適用 | — |
| offload／shim | apple-*／minis-* 依 exec 名稱攔截，與架構無關（rootfs 若放了 placeholder 檔，要一起產生 x86_64 版，需確認） | 無 | 無 |
| 使用者可見差異 | `uname -m` 是 x86_64；`apk` 裝的是 x86_64 套件；從手機複製來的 arm64 原生執行檔不能跑（少見） | 與手機一致 | 與手機一致 |

**推薦 A**。和手機一致（B）的價值，抵不過數人月的工程量和 50 倍的效能差距。A 的核心技術（xlat 翻譯器、WHP VM 的設計）已在 Windows 驗證過。

---

## 5. 建置與交付

### 5.1 libc 與靜態連結（已實測）

| 組合 | 結果 |
|---|---|
| musl（Alpine）＋ ish（不含 librclone）全靜態 | 可跑，3.5 MB |
| musl ＋ ish ＋ librclone（c-archive），**靜態或動態** | **崩潰**：Go 執行期初始化時讀 argc/argv（`runtime.sysargs`），musl 呼叫 init_array 不傳這些引數 |
| glibc 2.36 ＋ ish ＋ librclone，動態 glibc、靜態 sqlite | 可跑；需要 GLIBC_2.34 |
| **glibc 全靜態** ＋ ish ＋ librclone（Go 加 `netgo,osusergo` 標籤） | **可跑**，連結時沒有 NSS 警告；52 MB，剝除符號後 45 MB |

建議：
- **用 glibc 全靜態連結**，不挑發行版（Alpine、NixOS 也能跑）。
- 要退而求其次，就在舊的 glibc 基底上動態連結 glibc（例如 manylinux2014，glibc 2.17）。
- 若堅持 musl，就讓 Go 擁有 `main`：ish-cli 改成 cgo 程式，Go 的 main 呼叫 C 的入口。這樣 Go 執行期正常啟動，不必再當 c-archive 載入。但 ish-cli 的建置方式會因此改變。

### 5.2 librclone 的 Linux c-archive

- Android 已用 GOOS=linux 編過 gomobile 版，Go 程式碼本身可在 Linux 編譯。
- 實測唯一的阻礙：`tsnet/tsnet.go` 的 `SetDefaultRouteInterface` 呼叫了 `netmon.UpdateLastKnownDefaultRouteInterface`，這是 tailscale 在 Darwin 才有的函式。要拆成 `//go:build darwin || ios` 與其他平台的空實作兩個檔案。這是 MinisApp 倉庫的改動，本次沒有動；PoC 只在容器裡的副本打樁。
- 指令：`CGO_ENABLED=1 GOOS=linux GOARCH=arm64|amd64 go build -buildmode=c-archive -trimpath -ldflags="-s -w" -tags ts_omit_logtail,ts_omit_portmapper,netgo,osusergo ./librclone`
- 產物 75 MB（.a）。x86_64 需要 C 交叉編譯器：最簡單是在 `--platform linux/amd64` 容器裡編（OrbStack 經 Rosetta，可行但慢）；也可以用 `zig cc -target x86_64-linux-gnu`。

### 5.3 sqlite 與大小

- sqlite 靜態連結（Debian 的 `libsqlite3.a`，Alpine 的 `sqlite-static`）。
- 執行檔大小：預估 linux-arm64 約 45 MB、linux-x86_64 約 45–50 MB（剝除符號後；大部分是 librclone 的 Go 執行期）。darwin-arm64 是 49 MB。

### 5.4 命名與手機端

- 輸出：`deps/build/ish-cli/ish-cli-linux-arm64`、`ish-cli-linux-x86_64`，放進 `BotAssets.xcassets/ish-cli-linux-*.dataset`。
- `RemoteISHRules.platformKey`：
  - `os` 要接受 `linux`。
  - arch 要多接受 `x86_64`／`amd64`，對應 `x86_64`。
  - 並且依 `uname -s` 決定 rootfs 資產（arm64 用 `ish-cli-rootfs`，x86_64 用新的 `ish-cli-rootfs-x86_64`）。
- Linux 上不需要 codesign 或 entitlement。

---

## 6. 按檔案列出要改的地方

### 6.1 ish-arm64（本分支已完成的標 ✅）

| 檔案 | 改動 | 目標 |
|---|---|---|
| ✅ `asbestos/gadgets-generic.h`、`crypto.S` | PAGE／PAGEOFF | arm64 |
| ✅ `fs/fake.c`、`fs/real.c`、`util/strl.h` | stat 欄位、F_GETPATH、strlcpy | 共用 |
| ✅ `fs/netlink.c`、`fs/sock.c` | AF_PACKET | 共用 |
| ✅ `main.c` | execinfo、mcontext、記憶體回報 | 共用 |
| ✅ `kernel/task.c` | 執行緒堆疊 512 KB | 共用 |
| ✅ `kernel/calls.c`、`kernel/fork.c` | `_Atomic` 初始值 | glibc |
| `main.c` | 崩潰復原的 Linux mcontext 分支（JIT 才需要） | arm64 JIT |
| `util/macopt.h` 與各處的 `ISH_MAC_OPT` | 拆成 `ISH_HOST_OPT`（路徑快取、精確 TLB、程式碼頁追蹤）與 `ISH_SBA`／`ISH_VM` | 共用，可大幅縮小 Linux 與 Mac 的落差 |
| `asbestos/guest-arm64/jit.c`、`jit.h` | 移植 spike/win-arm64 的 40afc5f4 與 f8449352 的 Linux 版：memfd 雙重映射、`__builtin___clear_cache`、拿掉 W^X 的執行緒開關 | arm64 JIT |
| `meson.build` | `-Djit=true` 放行 linux/aarch64；Linux 的 CLI 改成靜態連結 | 共用 |
| `kernel/sba.c`、`sba.h` | mach_vm_* 改成 mmap／memfd／mremap；fork 複製改用 soft-dirty | arm64 fastmem |
| 新增 `kernel/kvm.c`（介面同 `kernel/hvf.h`） | KVM 引擎，以 MMIO 為底線處理退出 | arm64 VM（選配） |
| 新增 `kernel/engine.h` | 與引擎無關的 `engine_describe()`、`engine_is_vm()`，給 ish-cli 用 | 共用 |
| 從 port/windows 併入：`asbestos/guest-x86_64/*`、`guest-x86/xjit.*`、`vdso/x86_64`、`kernel/arch/x86_64/*`、`emu/arch/x86/*` 的相關 commit | x86_64 guest；`FASTMEM` 的 Linux 版（mmap 保留區、SIGSEGV 處理、soft-dirty 複製） | x86_64 |
| 新增 `tools/cross/linux-cli.sh` | 用 docker 編 glibc 全靜態版（兩種架構） | 交付 |

### 6.2 MinisApp（本次沒有改，只列出）

| 位置 | 改動 |
|---|---|
| `deps/ish-cli/ish_cli.c` 第 33、44、47、52 行的 include | libproc、sys/proc_info、sysctl、mach 改成條件引入 |
| 同檔約 1245–1280 行，`pid_has_port`／`peer_uid` | Linux 讀 `/proc/net/tcp` 找本機埠對應的 uid（該檔直接有 uid 欄位，比 macOS 的逐行程掃描簡單） |
| 同檔約 1461 行 `task_info`、1470 與 1502 行 `hw.memsize` | `/proc/self/statm`、`sysinfo()` |
| 同檔約 1639 行 `kern.hv_support`、1643 行 `hw.machine` | `access("/dev/kvm", R_OK\|W_OK)`、`uname()` |
| 同檔約 1484 與 1590 行 `hvf_describe/hvf_on` | 改用與引擎無關的 API（上表的 `kernel/engine.h`）。Linux 上沒有 `ISH_HVF`，hvf.h 是空的，**不改會編不過** |
| `deps/build_ish_cli.sh` | 新增 linux-arm64、linux-x86_64 兩個目標（docker 建置，`-DLOG_HANDLER_DPRINTF`，不連 framework） |
| `deps/build_rclone_linux.sh`（新增） | 見 §5.2 |
| `deps/rclone-mobile/tsnet/tsnet.go` | Darwin 專屬呼叫拆成依建置標籤的兩個檔案 |
| `deps/build_ish_macos.sh` 的對應物 | Linux 版的 libish 建置 |
| `RemoteISH.swift` 的 `platformKey`、`deploy` | 見 §5.4；錯誤訊息「runs on a Mac with Apple silicon」要更新 |
| `deps/prepare_alpine_rootfs.sh` | 產生 x86_64 版的 fakefs rootfs zip |
| `deps/ish-cli/test_ish_cli.py` | 讓它能透過 ssh 在 Linux 主機上跑 |

---

## 7. 工作量與風險

### 7.1 工作量（1 名熟悉此 codebase 的工程師）

| 項目 | 天數 |
|---|---|
| Linux arm64：libish 編過並執行（**已完成**） | — |
| Linux arm64：ish-cli 移植（§6.2）、librclone Linux 版、glibc 全靜態建置腳本、test_ish_cli.py 在 Linux 跑通 | 4–6 |
| Linux arm64：JIT 移植 | 3–5 |
| `ISH_MAC_OPT` 拆分（可攜部分） | 2–3 |
| Linux arm64：shadow window／fastmem | 7–10 |
| Linux arm64：KVM（含找測試機） | 10–15 |
| Linux x86_64：併入 x86_64 guest、xjit、xlat，處理衝突 | 5–10 |
| Linux x86_64：FASTMEM 的 Linux 版 | 5 |
| Linux x86_64：手機端 rootfs 與平台選擇、測試 | 3–5 |
| Linux x86_64：KVM（移植 whp.c 與 vm.c） | 10 |

### 7.2 風險

1. **KVM 在目標環境中多半不存在**：雲端 VM 與容器都一樣。KVM 的投入回收有限，所以 JIT 與 fastmem 才決定 Linux 版的實際體驗。
2. **fork 與 shadow window**：Linux 沒有行程內的 COW 複製。fork＋exec 頻繁的負載（shell、make、git）對複製策略很敏感，要先量 Windows 線的寫入追蹤式複製在 Linux 上的成本。
3. **兩條線合併**（x86_64）：macOS 線與 Windows 線各有 100 多個獨有 commit，memory、signal、task 都重度修改過；建議用一個 Linux 整合分支漸進合併，而不是一次合到底。
4. **宿主頁大小**：4 KB、16 KB、64 KB 的 Linux arm64 都有。macOS 線已處理 16 KB 宿主與 4 KB guest 的組合，但 64 KB 沒有驗證過。
5. **Go＋musl**：已確認必須用 glibc，或改由 Go 擁有 main。
6. **安全模型**：
   - Linux 上 ish-cli 以使用者身分執行，沒有 App Sandbox。
   - 給 netfs 用的 127.0.0.1 中繼「只服務本使用者的行程」：Linux 用 `/proc/net/tcp` 的 uid 判斷，比 macOS 準確。
   - 多使用者主機上，Unix socket 目錄的權限（0700）一樣有效。
7. **不確定**：
   - KVM memslot 的上限與效能。
   - SMCCC filter 在發行版核心中是否普遍可用。
   - x86_64 rootfs 是否需要另外產生 offload placeholder。

---

## 8. 最小 PoC 計畫

### 8.1 先做 linux-arm64

依賴最少、已經跑通一半，而且 Raspberry Pi、Ampere 與 Graviton 都是 arm64 使用者。

| 步驟 | 內容 | 狀態 |
|---|---|---|
| 1 | Linux arm64 容器中編 libish（直譯器） | ✅ 已完成 |
| 2 | boot → exec `uname -a` → fork＋exec、管線 → `apk add`（網路與 DNS） | ✅ 已完成 |
| 3 | fakefs：手機那份 rootfs zip 直接解開後 `-f` 掛載 | ✅ 已用 fakefsify 產生的同格式驗證；手機的 zip 待用同一流程驗證 |
| 4 | librclone Linux c-archive ＋ ish，glibc 全靜態連結 | ✅ 已完成（tsnet 打樁） |
| 5 | ish_cli.c 移植（§6.2）→ `ish-cli serve` → `exec uname -a` | 待做 |
| 6 | mount netfs：在 Linux 主機上用 ssh `-R` 轉發 Unix socket 到手機的 WebDAV，跑 `test_ish_cli.py` | 待做 |
| 7 | 移植 JIT，重量 §2.3 的三個負載 | 待做 |

### 8.2 驗證環境

| 環境 | arm64 | x86_64 | /dev/kvm | 用途 |
|---|---|---|---|---|
| OrbStack 容器（本機 M4 Pro） | ✅（原生） | ✅（Rosetta） | ❌ | 建置、功能、直譯器與 JIT 測試（本次 PoC 用的就是它） |
| Lima／UTM 的 Linux VM，開 Virtualization.framework 巢狀虛擬化（M3 以上、macOS 15 以上） | ✅ | — | 可能有（不確定，要驗證） | **arm64 KVM 開發的首選**，不必另找硬體 |
| Raspberry Pi 5（Pi OS 64 位元） | ✅ | — | ✅ | 真實使用者環境、4 KB 頁 |
| 雲端 arm64 裸機（AWS `*.metal`、Hetzner Ampere） | ✅ | — | ✅ | KVM 效能 |
| Windows 測試機上的 WSL2（10.1.1.32），開 `nestedVirtualization` | — | ✅ | 可能有（不確定） | x86_64 KVM |
| 一般雲端 VM | ✅／✅ | | ❌ | 驗證「沒有 KVM 時自動退回 JIT」 |

### 8.3 重現指令（本次 PoC）

```sh
# arm64：直譯器版 ish
docker run -d --name ishlx -v "$PWD":/src:ro alpine:3.21 sleep infinity
docker exec ishlx sh -c 'apk add clang lld meson ninja sqlite-dev sqlite-static linux-headers \
    python3 musl-dev build-base libarchive-dev && cp -a /src /w && cd /w && \
    CC=clang meson setup /b -Dguest_arch=arm64 -Dbuildtype=release && ninja -C /b'
docker exec ishlx sh -c 'mkdir /rootfs && wget -qO- https://dl-cdn.alpinelinux.org/alpine/v3.21/releases/aarch64/alpine-minirootfs-3.21.3-aarch64.tar.gz | tar xz -C /rootfs && /b/ish -r /rootfs /bin/uname -a'

# glibc 全靜態 ＋ librclone（golang:1.25-bookworm 容器；librclone.a 見 §5.2）
clang -static -fuse-ld=lld -Wl,--undefined=MinisRcloneInitialize -o ish-static \
    ish.p/*.o libish.a libish_emu.a libfakefs.a librclone.a -lsqlite3 -lm -lpthread -ldl
```
