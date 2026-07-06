# NTloader 修改日志

## 版本：v3.0.7-custom-bcd
### 日期：2025-07-06

---

## 一、功能新增：自定义 BCD 模式

### 需求背景
用户希望使用自定义 BCD（Boot Configuration Data）文件替代 ntloader 内置的编译 BCD，从而无需指定 `wim`/`vhd`/`file`/`ram` 参数，因为自定义 BCD 中已包含完整的启动配置信息（wim/vhd 路径、winload 路径等）。

### 新增命令行参数
```
bcd=BCD             # 在 initrd.cpio 中搜索，然后搜索 ESP
bcd=(mem)/BCD       # 仅在 initrd.cpio 内存中搜索
bcd=/BCD            # 优先 uuid 匹配设备 → ESP
bcd=(hd0,gpt1)/BCD  # 磁盘分区（暂不支持，报错退出）
bcd=$root/BCD       # 根设备路径，等同于 bcd=/BCD
```

---

## 二、修改文件清单

### 1. `include/cmdline.h` (+3 行)
**改动：** `struct nt_args` 新增字段。

```c
uint8_t bcd_source;     /* 0=none, 1=initrd, 2=esp, 3=disk */
```

- `bcd_source` 用于标识 BCD 文件来源，决定搜索策略和容错行为。

---

### 2. `kern/cmdline.c` (+46 行)
**改动：** 在参数解析循环中增加 `bcd=` 分支。

路径分类逻辑：
| 前缀 | bcd_source | 行为 |
|------|-----------|------|
| `(mem)/xxx` | 1 | 去掉 `(mem)/` 前缀，仅在 initrd.cpio 内存中搜索 |
| `(mem)/` (裸名) | 1 | `bcd_name` 置空，仅搜索 initrd |
| `(hd0,gpt1)/xxx` | 3 | 磁盘分区路径，暂不支持，报错退出 |
| `$root/xxx` | 2 | GRUB 根设备路径，走 ESP/uuid 搜索 |
| `/xxx` 或 `xxx` | 2 | 绝对路径或裸名，走 ESP/uuid 搜索 |

关键代码段：
```c
else if (strcmp (key, "bcd") == 0)
{
    snprintf (args.bcd_name, 64, "%s", value);
    args.boottype = NTBOOT_BCD;
    /* 路径前缀分类 */
    if (value[0] == '(' && value[1] == 'm' && value[2] == 'e' && ...)
        args.bcd_source = 1;  // initrd only
    else if (value[0] == '(' && value[1] == 'h' && value[2] == 'd')
        args.bcd_source = 3;  // disk partition
    else
        args.bcd_source = 2;  // ESP / uuid device
}
```

---

### 3. `include/efifile.h` (+2 行)
**改动：** 导出新的 ESP 文件读取函数。

```c
extern int efi_load_sfs_file (EFI_HANDLE handle, const char *path,
                              void **data_out, UINTN *len_out);
```

---

### 4. `kern/efifile.c` (+64 行)
**改动：** 新增 `efi_load_sfs_file()` 函数，复用 `efi_load_sfs_initrd()` 的模式。

功能：通过 EFI Simple File System Protocol 从 ESP 分区读取指定路径的文件。
- 接受设备句柄和 UTF-8 文件路径
- 返回动态分配的数据指针和长度
- 找不到文件时返回 -1（不 die），由调用方决定是否报错

```c
int efi_load_sfs_file (EFI_HANDLE handle, const char *path,
                       void **data_out, UINTN *len_out)
{
    // 打开 SFS → OpenVolume → Open → SetPosition 获取大小 → Read → Close
    // 失败时返回 -1，不终止程序
}
```

---

### 5. `kern/payload.c` (+105 行，重写 `extract_initrd`)
**改动：** 核心逻辑重构，支持多来源 BCD 加载。

#### 新增辅助函数
| 函数 | 用途 |
|------|------|
| `load_bcd_from_esp()` | 从 ESP 读取 BCD，写入 vdisk，更新 `nt_cmdline->bcd` |
| `load_default_bcd()` | 加载内嵌 BCD_RAW，写入 vdisk |

#### `extract_initrd()` 新流程
```
if (bcd_name 已设置)
  ├─ source=3 (磁盘分区) → die("不支持")，无回退
  ├─ cpio_extract 遍历 initrd → add_file 匹配文件名
  ├─ source=1 (仅 initrd) → 找不到 → die("not found in initrd")
  └─ source=2 (ESP/uuid) → initrd 找不到 → 尝试 ESP → 找不到 → die()
else
  └─ 加载内置 BCD_RAW → cpio_extract → bcd_patch_data
```

#### `add_file()` 回调
- 保持原有 bootmgr 检测逻辑
- 新增：若文件名匹配 `bcd_name`，更新 `nt_cmdline->bcd` 指针和长度
- 所有提取的文件均通过 `vdisk_add_file()` 写入虚拟磁盘（bootmgr 从 vdisk 读取 BCD）

#### 关键设计决策
- **不回退内置 BCD**：自定义 BCD 模式下找不到文件直接 `die()`，保留错误信息供排查
- **vdisk 写入必须**：bootmgr 只能通过 vdisk 虚拟文件系统接口读取 `/BCD`，即使从 ESP 读出文件也必须写入 vdisk
- **`NTBOOT_BCD` 补丁策略**：`bcd_patch_data()` 在此模式下仅补丁 BootMgr timeout 和 Options 设置，跳过设备路径和 winload/sysroot 补丁

---

### 6. `libnt/bcd.c` (+67 行)
**改动：** `bcd_patch_data()` 新增 `NTBOOT_BCD` 处理分支。

```c
if (nt_cmdline->boottype == NTBOOT_BCD)
{
    /* 仅补丁 Options 和 BootMgr timeout */
    bcd_patch_u64 (&hive, objects, GUID_BOOTMGR, BCDOPT_TIMEOUT, ...);
    bcd_patch_sz  (&hive, objects, GUID_OPTN, BCDOPT_CMDLINE, ...);
    bcd_patch_bool(&hive, objects, GUID_OPTN, BCDOPT_TESTMODE, ...);
    // ... 其他 Options 设置 ...
    /* 后缀替换 .exe ↔ .efi */
    if (efi_systab) bcd_replace_suffix (L".exe", L".efi");
    else            bcd_replace_suffix (L".efi", L".exe");
    return;  /* 跳过设备路径、winload、sysroot 补丁 */
}
```

跳过的补丁：
- `bcd_patch_dp()` — 设备路径（分区 UUID、磁盘 ID、文件路径）
- `BCDOPT_WINLOAD` / `BCDOPT_SYSROOT` — 启动加载器路径和系统根目录
- BootMgr default object / order
- Resume / Ramdisk 对象

---

### 7. `docs/cmdline.md` (+18 行)
**改动：** 新增 bcd 参数文档段落。

说明三种路径格式及其搜索行为，以及找不到文件时的错误处理。

---

### 8. `docs/menu.md` (+18 行)
**改动：** 在 GRUB2 和 GRUB4DOS 菜单示例中增加自定义 BCD 条目。

```
menuentry "Boot Windows NT6+ (Custom BCD)" {
    search -s -f /path/to/ntloader
    probe -s dev_uuid -u $dev
    if [ "${grub_platform}" = "efi" ]; then
        linux /path/to/ntloader uuid=${dev_uuid} bcd=BCD
        initrd /path/to/initrd.cpio
    else
        linux16 /path/to/ntloader uuid=${dev_uuid} bcd=BCD
        initrd16 /path/to/initrd.cpio
   fi;
}
```

---

## 三、编译验证

| 架构 | 产物 | 状态 |
|------|------|------|
| i386 | ntloader.i386 (PE32 EFI) | ✓ |
| x86_64 | ntloader / ntloader.x86_64 (bzImage + PE32+ EFI) | ✓ |
| arm64 | ntloader.arm64 (PE32+ EFI) | ✓ |

---

## 四、架构约束与已知限制

### bootmgr 只能从 vdisk 读取文件
bootmgr.exe / bootx64.efi 运行时仅通过 ntloader 提供的 vdisk 虚拟文件系统接口读取 `/BCD`。因此任何来源的 BCD（initrd 内存、ESP 分区）都必须先写入 vdisk 才能被引导组件发现。

### 磁盘分区读取暂不支持
`(hd0,gpt1)/xxx` 格式的路径目前直接报错。ntloader 在 BIOS 模式下仅有 INT 13h 原始磁盘访问，无 FAT/NTFS 文件系统驱动。EFI 模式下有 EFI_SIMPLE_FILE_SYSTEM_PROTOCOL 可读 ESP 分区。

### `$root` 变量处理
GRUB 在传递命令行前会展开 `$root`，因此 `bcd=$root/BCD` 实际到达 ntloader 时已是 `bcd=(hd0,gpt1)/BCD`。ntloader 端的 `$root` 识别作为安全兜底。
