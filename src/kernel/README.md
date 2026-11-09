# xbox_kernel — Xbox Kernel Replacement Layer

Replaces all 371 Xbox kernel exports (347 function ordinals + 24 data exports) with Win32 equivalents. This is the foundation layer that every recompiled game needs — it provides memory layout, file I/O, threading, synchronization, and hardware abstraction.

All 371 ordinals are routed: every export now has either a per-ordinal `bridge_*` wrapper (real implementation or a documented stub) or a kernel data export entry. Verified by `tools/kernel_audit/test_bridge_ordinals.py`, which cross-checks routing, argument sizes, and data exports against the reference export table.

## Files

| File | LOC | Purpose |
|------|-----|---------|
| `kernel.h` | 829 | Master public header — all types, constants, and function prototypes |
| `xbox_memory_layout.h` | 204 | Memory layout constants and API |
| `xbox_memory_layout.c` | 534 | Memory mapping (CreateFileMapping + 28 mirror views) |
| `kernel_bridge.c` | 8,390 | Core dispatcher — thunk table, ICALL resolution, all 371 per-ordinal bridges, kernel data exports |
| `kernel_file.c` | 834 | File I/O — NtCreateFile, NtReadFile, path translation |
| `kernel_thread.c` | 344 | Threading — PsCreateSystemThreadEx, thread priorities |
| `kernel_sync.c` | 547 | Synchronization — events, semaphores, mutexes, critical sections |
| `kernel_memory.c` | 323 | Memory allocation — MmAllocateContiguousMemory, page alloc |
| `kernel_rtl.c` | 334 | Runtime library — string ops, memory copy, ANSI/Unicode conversion |
| `kernel_hal.c` | 453 | Hardware abstraction — PCI, timers, DPC, IRQLs |
| `kernel_crypto.c` | 409 | Cryptography — SHA1, RC4, HMAC |
| `kernel_keys.c` | 460 | Console keys - key file behind XboxHDKey, XboxSignatureKey and the alternate keys |
| `kernel_thunks.c` | 414 | Thunk layer for recompiled code → kernel dispatch |
| `kernel_ob.c` | 126 | Object manager — handle table, reference counting |
| `kernel_io.c` | 242 | Device I/O control |
| `kernel_path.c` | 199 | Xbox path parsing (`\Device\CdRom0\` → Windows path) |
| `kernel_pool.c` | 49 | Pool memory allocator |
| `kernel_xbox.c` | 121 | Misc Xbox APIs (XeLoadSection, etc.) |

## Memory Layout

The Xbox has 64 MB of unified RAM. We reproduce the exact address layout using `CreateFileMapping` + `MapViewOfFileEx`:

```
Xbox VA Range          Purpose                  Size
─────────────────────────────────────────────────────
0x00010000-0x00010BCC  XBE header               ~3 KB
0x00011000-0x002BBFFF  .text (code)             2.73 MB
0x0036B7C0-0x003B2363  .rdata (constants)       283 KB
0x003B2360-0x0076FFFF  .data (globals + BSS)    3.8 MB
R+0x00000              RW data copy             256 KB
R+0x40000              Kernel data exports      128 KB
R+0x60000              TLS area                 64 KB
R+0x80000              Stack (8 MB, grows down) 8 MB
R+0x880000-0x03FFFFFF  Heap (bump allocator)    rest of RAM
```

`R` is the toolkit region base, `g_xbox_region_base`: the first 64 KB
boundary above the highest loaded section, and never below `0x00700000`.
An image that ends below `0x00700000` gets the addresses above
(`R = 0x00700000`, kernel data at `0x00740000`). A larger image moves the
whole region above it. The stack shrinks, down to 1 MB, when a full 8 MB
would leave less than 16 MB of heap.

### Why CreateFileMapping?

The Xbox has **mirror regions** — the same physical memory appears at multiple virtual addresses (26-bit address bus wrapping). `CreateFileMapping` gives us true aliases where writes through one address are instantly visible at all mirrors. `VirtualAlloc` would give separate copies.

We create 28 mirror views covering 1.75 GB of address space:

```c
// The core mapping
HANDLE h = CreateFileMapping(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, 64*1024*1024, NULL);

// Primary view at Xbox base (0x10000000 on host)
MapViewOfFileEx(h, FILE_MAP_ALL_ACCESS, 0, 0, XBOX_TOTAL_RAM, target_base);

// Mirror views every 64 MB
for (int i = 1; i < 28; i++)
    MapViewOfFileEx(h, FILE_MAP_ALL_ACCESS, 0, 0, XBOX_TOTAL_RAM, target_base + i * 64MB);
```

### Global State

```c
// Defined in xbox_memory_layout.c, used everywhere
extern ptrdiff_t g_xbox_mem_offset;  // Add to Xbox VA → get native pointer

// Simulated x86 registers (the register model)
extern uint32_t g_eax, g_ecx, g_edx, g_esp;  // Volatile
extern uint32_t g_ebx, g_esi, g_edi;          // Callee-saved
extern uint32_t g_seh_ebp;                     // SEH frame pointer
```

### API

```c
// Initialize — call FIRST before anything else
BOOL xbox_MemoryLayoutInit(const void *xbe_data, size_t xbe_size);
void xbox_MemoryLayoutShutdown(void);

// Query
void     *xbox_GetMemoryBase(void);    // Native pointer to Xbox VA 0
ptrdiff_t xbox_GetMemoryOffset(void);  // g_xbox_mem_offset value
BOOL      xbox_IsXboxAddress(uintptr_t address);
HANDLE    xbox_GetMappingHandle(void); // For creating additional mirror views

// Heap (bump allocator, no free)
uint32_t xbox_HeapAlloc(uint32_t size, uint32_t alignment);
void     xbox_HeapFree(uint32_t xbox_va);  // No-op currently
```

### Customizing for Your Game

Edit `xbox_memory_layout.h` to match your XBE's section layout:

```c
#define XBOX_TEXT_VA       0x00011000   // From XBE section headers
#define XBOX_TEXT_SIZE     2863616      // .text section size
#define XBOX_RDATA_VA      0x0036B7C0   // .rdata section
// ... etc
```

The `xbe_parser` tool outputs these values for any XBE.

## Kernel Thunk Table

The Xbox kernel exposes functions via ordinal numbers. Games import them through a thunk table at a fixed address. We reproduce this:

```c
// The thunk table lives at the same Xbox VA as the original
#define XBOX_KERNEL_THUNK_TABLE_BASE  0x0036B7C0
#define XBOX_KERNEL_THUNK_TABLE_SIZE  147

// Each entry maps ordinal → function pointer (as synthetic VA)
extern ULONG_PTR xbox_kernel_thunk_table[147];
```

### Initialization

```c
xbox_kernel_init();         // Populate thunk table with ordinal → function mappings
xbox_kernel_bridge_init();  // Write thunk entries into Xbox memory, set up kernel data area
```

### Kernel Data Exports

Some kernel ordinals are data exports (not functions). We allocate a kernel data area:

```c
#define XBOX_KERNEL_DATA_BASE  (g_xbox_region_base + XBOX_REGION_KDATA_OFF)  /* 0x00740000 for a small image */

// Offsets within the data area
#define KDATA_HARDWARE_INFO     0x000  // XBOX_HARDWARE_INFO struct
#define KDATA_KRNL_VERSION      0x010  // XBOX_KRNL_VERSION struct
#define KDATA_TICK_COUNT        0x020  // KeTickCount (updated by timer)
#define KDATA_HD_KEY            0x030  // XboxHDKey (16 bytes)
#define KDATA_EEPROM_KEY        0x050  // XboxEEPROMKey (16 bytes)
// ... more at documented offsets
```

### Console Keys

XAPI signs save games with HMAC-SHA1 keyed from the `XboxSignatureKey`,
`XboxAlternateSignatureKeys` and `XboxHDKey` data exports. They are zeros
unless the runtime is given the keys of a console, so a title's signatures
match no console's. `kernel_keys.c` fills them from a local text file during
`xbox_kernel_bridge_init()`, before the title's entry point:

- `RECOMP_XBOX_KEYS=<file>` names the file, and only the variable does: there
  is no default location, so the keys never sit inside a save tree a player
  might copy and share.
- One `name = 32 hex digits` per line, `#` starts a comment, names are not
  case sensitive:

  ```
  XboxCertificateKey = <32 hex digits>
  XboxHDKey          = <32 hex digits>
  # XboxSignatureKey = <32 hex digits>   (optional, used instead of the derivation)
  ```

- `XboxHDKey` is copied as given. `XboxSignatureKey` and each of the 16
  `XboxAlternateSignatureKeys` are `HMAC-SHA1(XboxCertificateKey, field)`
  truncated to 16 bytes, where `field` is the matching key field of the loaded
  XBE's certificate.
- The values are yours: the toolkit contains none and cannot obtain them. Keep
  the file out of your project and out of anything you share.
- Nothing from the file is logged. A loaded key is named only by the first 8 hex
  digits of its SHA-256, a rejected line only by its number and the reason, and
  the file's path not at all. A missing, empty or unreadable file leaves the
  exports zero, as before, and prints one notice.

## File I/O

Xbox file I/O uses NT-style APIs (NtCreateFile, NtReadFile). We translate Xbox paths to Windows:

```
Xbox Path                    → Windows Path
───────────────────────────────────────────────
\Device\CdRom0\Data\foo.dat → <game_dir>\Data\foo.dat
D:\Data\foo.dat              → <game_dir>\Data\foo.dat
T:\save.dat                  → <save_dir>\TitleData\save.dat
Z:\cache.dat                 → <cache_dir>\Partition5\cache.dat
\Device\Harddisk0\Partition4\x.cab → <cache_dir>\Partition4\x.cab
```

### Path Setup

```c
// Call early — before game tries to open files
xbox_path_init("Burnout 3 Takedown", "saves");
```

`save_dir` defaults to `$XDG_DATA_HOME/xboxrecomp` (POSIX) or
`%LOCALAPPDATA%\xboxrecomp` (Windows). The title's own saves,
`\Device\Harddisk0\Partition1\UDATA` and `...\TDATA` (where XAPI maps U: and T:),
go to `<save_dir>/UDATA` and `<save_dir>/TDATA`, and its scratch, `...\CACHE`,
to `<save_dir>/TitleCache`, which keeps the cache a title writes out of the
game dir. It is not `CACHE`: the cache partitions already use
`<save_dir>/Cache`, which is the same folder on a case-insensitive host.
`RECOMP_SAVE_DIR=<dir>` moves just those three under `<dir>` (created if
missing; absolute, and under Wine a DOS path such as `Z:\home\me\run\save`),
so a scripted run can start from an empty save without touching the rest of
the save dir.

The cache partitions, `\Device\Harddisk0\Partition3` to `Partition5` (X:, Y:
and Z: on the console; the utility drives XAPI mounts for a title), get one
folder each, `<cache_dir>/Partition3` to `/Partition5`, as they are separate
volumes on the console: a title with two of them mounted (Forza Motorsport
puts Z: on Partition5 and its secondary utility drive N: on Partition4) must
not see one file through both, and formatting one must not empty the other.
`Z:` opened without a mount is Partition5. Their device images
(`PartitionN.img`, which hold the FATX header the title formats) stay in the
save dir. The cache root `<cache_dir>` is `<save_dir>/Cache` unless:

- `RECOMP_CACHE_DIR=<dir>` puts it elsewhere -- a fast drive, say. The saves
  do not move with it. Created if missing; absolute is best, and the folder
  must be below a drive root (`R:\xboxrecomp`, not `R:\`) for the volatile
  mode below.
- `RECOMP_CACHE_VOLATILE=1` empties the cache partitions at every start and
  resets their images, so the title sees a first boot and installs its
  caches again, as if they were memory. Only `<cache_dir>/Partition3` to
  `/Partition5` are emptied: never the save dir, never `UDATA`, `TDATA` or
  `TitleCache`, never a link's target, and never at all when the cache root
  is empty, relative, a drive or share root, or inside one of the save trees
  (the mode is then off for the run and says so). On Windows the files the
  title creates there are `FILE_ATTRIBUTE_TEMPORARY`, so the OS keeps them
  in memory while it has room and writes them out only when it must; in a
  normal run they are written like any other file.

A build before this one kept every cache partition in `<save_dir>/Cache`
itself. Those files belong to no one partition, so they are not moved: the
title rebuilds its caches in the new folders, the runtime says once at start
that the old files are there, and deleting them reclaims the space.

## Threading

Xbox threads use `PsCreateSystemThreadEx` with NT-style parameters. We create Win32 threads with a wrapper that sets up the register context:

```c
// The kernel bridge creates a thread that:
// 1. Looks up the start routine via recomp_lookup()
// 2. Sets up ESP for the new thread
// 3. Calls the recompiled function
NTSTATUS xbox_PsCreateSystemThreadEx(
    PHANDLE ThreadHandle,
    ULONG   ThreadExtraSize,
    ULONG   KernelStackSize,
    ULONG   TlsDataSize,
    PULONG  ThreadId,
    PVOID   StartContext1,
    PVOID   StartContext2,
    BOOLEAN CreateSuspended,
    BOOLEAN DebuggerThread,
    PVOID   StartRoutine        // Xbox VA → resolved via recomp_lookup()
);
```

## Synchronization

Full implementations of:

| Xbox API | Win32 Implementation |
|----------|---------------------|
| NtCreateEvent | CreateEvent |
| NtSetEvent / KeSetEvent | SetEvent |
| NtWaitForSingleObject | WaitForSingleObject |
| NtWaitForMultipleObjectsEx | WaitForMultipleObjects |
| NtCreateSemaphore | CreateSemaphore |
| NtReleaseSemaphore | ReleaseSemaphore |
| RtlInitializeCriticalSection | InitializeCriticalSection |
| RtlEnterCriticalSection | EnterCriticalSection |
| RtlLeaveCriticalSection | LeaveCriticalSection |

## NTSTATUS Codes

```c
#define STATUS_SUCCESS                0x00000000
#define STATUS_TIMEOUT                0x00000102
#define STATUS_PENDING                0x00000103
#define STATUS_NO_MEMORY              0xC0000017
#define STATUS_ACCESS_DENIED          0xC0000022
#define STATUS_OBJECT_NAME_NOT_FOUND  0xC0000034
#define STATUS_OBJECT_NAME_COLLISION  0xC0000035
// ... full list in kernel.h

#define NT_SUCCESS(Status) ((NTSTATUS)(Status) >= 0)
```

## Calling Conventions

| Convention | Used By | Example |
|-----------|---------|---------|
| `__stdcall` | Most kernel functions | `xbox_NtCreateFile(...)` |
| `__fastcall` | Kf* and ObfDereference | `xbox_KfRaiseIrql(NewIrql)` |
| `__cdecl` | Variadic functions | `xbox_DbgPrint(format, ...)` |
