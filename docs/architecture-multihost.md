# ish 多平台架構與分支統一方案

目標：同一份程式碼支援 Windows / Linux / macOS（含 iOS）宿主，arm64 / x86-64 宿主 CPU，arm64 / x86 / x86_64 guest；平台共用最多，平台特性可單獨定製，並能建出不同產品。

## 1. 分層

```
products/         產品：ish CLI、ish --serve、iOS App、Mac App、Windows exe、Linux 靜態包
 └─ main.c / app/ / platform/windows/serve.c …（只做組裝與 I/O 外殼）
core/             與宿主、guest 都無關：kernel/ fs/ util/
guest/<isa>/      guest 前端：emu/arch/{arm64,x86}、kernel 的 ABI 差異（信號幀、syscall 表）
engines/          執行引擎，每個都實作同一個「跑一段 guest」介面
   interp        gadget 直譯器（每個宿主 ISA 一份 gadgets-<host>/）
   jit           arm64 guest → arm64 宿主 JIT（asbestos/guest-arm64/jit.c）
   xjit / xlat   x86/x86_64 guest → x86_64 宿主
   vm            位址空間原樣執行：HVF（macOS）、WHP（Windows）、hostproc（Linux，規劃中）、KVM（選配）
platform/         宿主抽象層（HAL）
   host.h        能力巨集：ISH_HOST_WINDOW、ISH_HOST_VM …（編譯期）
   hostmem.h     guest window、故障重導、px_vm_*（一個介面，各宿主一份實作）
   windows/ linux/ darwin/   各自實作；_WIN32/__APPLE__/__linux__ 只准出現在這裡
```

規則：

1. 核心程式碼測「能力」，不測作業系統。`#if defined(_WIN32) && defined(GUEST_X86_64)` 這類條件改成 `#if ISH_HOST_VM`。宿主有沒有某能力，由 `platform/host.h` 一處決定。
2. 執行期可用性（有沒有 hypervisor、沙箱允不允許 MAP_JIT）由能力自身的介面回答，例如 `px_vm_supported()`、`hvf_on()`，不放在巨集裡。
3. `ISH_MAC_OPT` 拆開：與平台無關的優化（路徑元件快取、精確 TLB 失效、P_CODE 追蹤）改為預設開啟，或用 `ISH_OPT_*` 單獨控制；只有依賴 Darwin 的部分（SBA shadow window、mach_vm_remap）留在 `ISH_HOST_*` 之下。
4. 產品差異只出現在 meson 選項與產品目錄裡，核心程式碼不放產品條件。meson 選項：`guest_arch`、`engine=interp|jit|xlat|vm`、`product=cli|serve|app`。

## 2. 引擎矩陣（目前狀態）

| 宿主 \ guest | arm64 guest | x86_64 guest |
|---|---|---|
| macOS/iOS arm64 | 直譯、JIT、AOT、HVF | 直譯（慢） |
| Windows x64 | 直譯 | xlat + window、WHP VM |
| Windows arm64 | 直譯、JIT（spike/win-arm64） | — |
| Linux arm64 | 直譯（explore/linux-cli 已跑通）；JIT 待移植 | — |
| Linux x64 | 不建議 | xlat + window（本分支）、hostproc（規劃） |

## 3. Linux 的效能路線（實測數據：tokyo，x86_64，CoreMark）

| 模式 | Iterations/s | 相對原生 |
|---|---|---|
| 原生 | 25,300 | 1.00× |
| gadget 直譯 | 666 | 0.03× |
| xjit | 1,518 | 0.06× |
| xlat（無 window） | 9,600 | 0.38× |
| xlat + window（ISH_FASTMEM=1/2，本分支） | 11,200–11,700 | 0.45× |

剩餘差距在翻譯本身：call/ret、r8–r15、間接派發（見 Windows xlat 的 micro 拆解）。要接近原生，只能讓 guest 碼原樣執行：

### hostproc（第二階段，不需特殊權限）

- 每個 guest 位址空間開一個宿主行程（stub）。它把 window 的 memfd 用 `MAP_SHARED|MAP_FIXED` 映射到 guest 原本的位址。ish 和 stub 看到同一批頁，所以 fork、mmap、檔案載入沿用現有的 window 邏輯。
- stub 啟動後安裝 seccomp filter：guest 的 syscall 一律回 `SECCOMP_RET_TRAP`，在 stub 內由 SIGSYS handler 寫入共享 mailbox，ish 回答後再返回。這和 whp.c 的 mailbox 協定相同，所以 `asbestos/guest-x86_64/vm.c` 可以不改。
- 只是不讓 stub 自己的程式碼被攔：filter 以 `instruction_pointer` 落在 stub 的程式碼頁內為條件放行。
- window 外的頁（MAP_SHARED 檔案等）缺頁時觸發 SIGSEGV，回報 `PX_VM_MEMORY`。vm.c 會把頁複製進 window，或改用翻譯執行（vm_leave）。
- 預期：計算密集接近原生（≥0.9×）。每個 syscall 多出 SIGSYS 和兩次跨行程喚醒的成本，估計每次 2–5 µs（自旋可再降），syscall 密集的負載可能反而比 xlat 慢，可在每個位址空間依統計自動退回 xlat。
- 為何不用 ptrace：每個 syscall 停兩次，加上 PTRACE_GETREGS，約 5–10 µs；在容器內常被 Yama 或 seccomp 擋。seccomp user-notif 需要 ish 代讀寫記憶體，但 window 是共享的，這一步其實不必。TRAP 加 mailbox 最便宜，而且三者都不需要 root 或 /dev/kvm。
- 限制：guest 不能映射在宿主保留區（vsyscall、stub 自身的頁）；x86_64 guest 需要 x86_64 宿主；rdtsc、cpuid 原樣暴露宿主 CPU。

第一階段（本分支已完成）：`platform/linux/window.c` 實作 window，`platform/linux/hostproc.c` 先回報「沒有後端」，vm.c 因此自動改用翻譯執行。

## 4. 現有分支與統一方案

| 分支 | 內容 | 與 macOS 主線（minis/fix-lp-m-sync 一系）的距離 |
|---|---|---|
| minis/ios（afa59c83） | iOS App 修正 | merge-base 2f2626e7；27 / 45 個 commit；試合併 9 個衝突檔 |
| minis/windows / port/windows | Windows 原生、x86_64 guest、xlat、WHP | merge-base 93ddbeda；141 / 112 個 commit；試合併 29 個檔、約 100 個 hunk（sock.c、memory.c、fake.c、signal.c、exit.c、time.c、task.c） |
| spike/win-arm64 | Windows arm64 JIT | 基於 Windows 分支 |
| explore/linux-cli | Linux arm64 宿主修正 | 基於 macOS 主線，1 個 commit |
| explore/linux-x64 → explore/linux-hostvm | Linux x64 宿主、window | 基於 port/windows |

許多衝突是同一修正在兩邊各自 cherry-pick 產生的 add/add 衝突，實際語意衝突少於數字所示。

建議順序（每一步都在 integ/unified 上做，完成後跑對應宿主的相容與效能套件再進下一步）：

1. **iOS → macOS 主線**：衝突最少，先合。驗證 App 建置與 vphone 冒煙測試。
2. **共用層先行**：在主線先合入本分支的 `platform/host.h`、`platform/hostmem.h`，以及 Linux 宿主修正（explore/linux-cli 的 1798f39a）。這樣 Windows 分支合進來時，`_WIN32` 條件已有對應的能力巨集，衝突量會減少。
3. **Windows 分支 → 主線**：衝突按檔案分組處理：
   - fs/sock.c、fs/fake.c：以主線行為為準，Windows 差異改成呼叫 platform/windows 的函式。
   - kernel/memory.c：FASTMEM 段整段取 Windows 版（主線沒有），其餘取主線。
   - signal/exit/time/task：逐 hunk 看，多為同一修正的兩種寫法。
4. **spike/win-arm64、explore/linux-hostvm** 依序 rebase 上去。
5. **建置矩陣 CI**：macOS arm64（App + CLI）、Linux arm64 / x64（靜態 CLI，Docker）、Windows x64 / arm64（MSYS2 CLANG64）。每個組合至少跑 CoreMark 與相容冒煙測試。
6. MinisApp 的各 submodule 改指向同一個 commit；舊平台分支只留標籤後停用。

第 3 步的衝突解法屬於取捨決策，需逐項確認後再執行，本分支未實際合併。
