/*
 * ===========================================================================
 *  usbBackup.c —— U 盘文件备份工具（按「硬件序列号」识别目标 U 盘）
 * ---------------------------------------------------------------------------
 *  功能：把电脑上指定的源文件夹，增量同步到指定 U 盘上的备份目录。
 *        变更判断依据 = 文件大小 + 文件最后修改时间（FILETIME 原始值），
 *        不计算哈希。
 *
 *  策略：
 *    * 只同步源侧「新增 / 修改」的文件；
 *    * 源文件被删除时，U 盘上的旧文件保留（防误删，相当于历史快照）；
 *    * 复制完成后，把源文件的 创建时间 / 访问时间 / 最后修改时间 全部同步到目标文件上；
 */

/* 要求至少 Windows Vista 的头文件声明（GetTickCount64 等 API 需要） */
#define _WIN32_WINNT 0x0600
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

/* ============================== 常量 / 全局 ============================== */

#define PATH_BUF_MAX        2048   /* 单条路径缓冲；超出即按「路径过长」报错 */
#define MAX_DRIVES          26     /* 最多 26 个盘符 */

typedef struct {
    unsigned long scanned;   /* 扫到的文件总数 */
    unsigned long added;     /* 新增（U 盘原本没有） */
    unsigned long updated;   /* 更新（大小或时间不一致） */
    unsigned long skipped;   /* 完全一致，跳过 */
    unsigned long failed;    /* 失败 */
} BackupStat;

/* 一个逻辑盘的信息，向导里用来列清单 */
typedef struct {
    WCHAR root[4];           /* 盘符根路径，如 "E:\" */
    WCHAR hwSerial[128];     /* 硬件序列号；取不到时是 "-" */
    UINT  type;              /* GetDriveTypeW 的返回值 */
    double availGb;          /* 可用空间 GB */
    double totalGb;          /* 总空间 GB */
} DriveInfo;

static WCHAR g_sourceDir[PATH_BUF_MAX];   /* 电脑侧源文件夹（绝对路径） */
static WCHAR g_backupDir[PATH_BUF_MAX];   /* U 盘侧备份目录（相对 U 盘根 / 绝对路径） */
static WCHAR g_hwSerial[128];             /* 目标 U 盘的硬件序列号（认盘用） */
static BOOL  g_abort = FALSE;             /* 遇到致命错误置位，逐层退出 */
static unsigned long g_detailPrinted = 0; /* 已打印的明细行数 */

/* =============================== 小工具函数 ============================== */

/* 宽字符 -> 当前控制台代码页（中文系统即 GBK）。
 * 返回静态轮转缓冲（共 4 个），便于在同一次 printf 里打印多个路径。 */
static const char *toAnsi(const WCHAR *w) {
    static char buf[4][PATH_BUF_MAX];
    static int idx = 0;
    char *p = buf[idx];

    idx = (idx + 1) % 4;
    if (w == NULL) {
        p[0] = '\0';
        return p;
    }
    if (WideCharToMultiByte(CP_ACP, 0, w, -1, p, PATH_BUF_MAX, NULL, NULL) <= 0)
        p[0] = '\0';
    return p;
}

/* 去掉首尾空白（含行尾的 CR），返回新的起点 */
static WCHAR *trimW(WCHAR *s) {
    WCHAR *e;

    while (*s == L' ' || *s == L'\t' || *s == L'\r' || *s == L'\n')
        s++;
    e = s + wcslen(s);
    while (e > s && (e[-1] == L' ' || e[-1] == L'\t' || e[-1] == L'\r' || e[-1] == L'\n'))
        *--e = 0;
    return s;
}

/* 打印最近一次 Win32 错误（含动作说明、路径、系统描述） */
static void reportError(const char *what, const WCHAR *path) {
    DWORD err = GetLastError();
    WCHAR *sysMsg = NULL;
    DWORD n;

    n = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
                       FORMAT_MESSAGE_IGNORE_INSERTS,
                       NULL, err, 0, (LPWSTR) &sysMsg, 0, NULL);
    while (n > 0 && (sysMsg[n - 1] == L'\r' || sysMsg[n - 1] == L'\n' || sysMsg[n - 1] == L' '))
        sysMsg[--n] = 0;

    printf("  [错误] %s（错误码 %lu）\n", what, (unsigned long) err);
    if (path != NULL)
        printf("         路径：%s\n", toAnsi(path));
    printf("         系统：%s\n", (n > 0) ? toAnsi(sysMsg) : "无法获取系统描述");
    if (sysMsg != NULL)
        LocalFree(sysMsg);
}

/* 打印当前时间，用于日志抬头 */
static void printNow(const char *prefix) {
    SYSTEMTIME st;

    GetLocalTime(&st);
    printf("%s%04d-%02d-%02d %02d:%02d:%02d\n", prefix,
           st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
}

/* 路径拼接：base + name，自动处理分隔符重复；超长返回 FALSE */
static BOOL pathJoin(WCHAR *out, const WCHAR *base, const WCHAR *name) {
    size_t bl = wcslen(base);
    const WCHAR *nm = name;
    size_t nl = wcslen(name);
    BOOL baseHasSep;
    BOOL needSep;

    baseHasSep = (bl > 0) && (base[bl - 1] == L'\\' || base[bl - 1] == L'/');
    if (baseHasSep && nl > 0 && (nm[0] == L'\\' || nm[0] == L'/')) {
        nm++;
        nl--;
    }
    needSep = (bl > 0) && !baseHasSep;
    if (bl + (needSep ? 1 : 0) + nl + 1 > PATH_BUF_MAX)
        return FALSE;

    wcscpy(out, base);
    if (needSep)
        wcscat(out, L"\\");
    wcscat(out, nm);
    return TRUE;
}

/* 统一分隔符为反斜杠，去掉末尾多余反斜杠（"E:\" 这种根路径保留原样） */
static void normalizePath(WCHAR *p) {
    WCHAR *s;
    size_t len;

    for (s = p; *s != 0; s++) {
        if (*s == L'/')
            *s = L'\\';
    }
    len = wcslen(p);
    while (len > 3 && p[len - 1] == L'\\')
        p[--len] = 0;
}

/* 递归创建目录（已存在不算失败） */
static BOOL ensureDir(const WCHAR *dir) {
    WCHAR buf[PATH_BUF_MAX];
    size_t len = wcslen(dir);
    size_t i;

    if (len == 0 || len + 1 > PATH_BUF_MAX)
        return FALSE;
    memcpy(buf, dir, (len + 1) * sizeof(WCHAR));

    /* 逐个分隔符截断，从 "E:\" 之后开始一级一级建，跳过根目录本身 */
    for (i = 0; i < len; i++) {
        WCHAR saved;

        if (buf[i] != L'\\' && buf[i] != L'/')
            continue;
        if (i == 0 || (i == 2 && buf[1] == L':'))
            continue;

        saved = buf[i];
        buf[i] = 0;
        if (!CreateDirectoryW(buf, NULL)) {
            DWORD e = GetLastError();

            if (e != ERROR_ALREADY_EXISTS) {
                SetLastError(e);
                return FALSE;
            }
            /* 同名文件占位：不是目录就算失败 */
            if ((GetFileAttributesW(buf) & FILE_ATTRIBUTE_DIRECTORY) == 0) {
                SetLastError(ERROR_ALREADY_EXISTS);
                return FALSE;
            }
        }
        buf[i] = saved;
    }

    /* 最后整条路径再建一次（覆盖末级目录） */
    if (!CreateDirectoryW(buf, NULL)) {
        DWORD e = GetLastError();

        if (e != ERROR_ALREADY_EXISTS) {
            SetLastError(e);
            return FALSE;
        }
        if ((GetFileAttributesW(buf) & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            SetLastError(ERROR_ALREADY_EXISTS);
            return FALSE;
        }
    }
    return TRUE;
}

/* child 是否位于 parent 之内（含两者完全相等），用于防止源/备目录互相包含 */
static BOOL isPathInside(const WCHAR *parent, const WCHAR *child) {
    size_t pl = wcslen(parent);
    size_t cl = wcslen(child);

    if (pl == 0 || cl == 0)
        return FALSE;
    while (pl > 1 && (parent[pl - 1] == L'\\' || parent[pl - 1] == L'/'))
        pl--;
    while (cl > 1 && (child[cl - 1] == L'\\' || child[cl - 1] == L'/'))
        cl--;
    if (cl < pl)
        return FALSE;
    if (_wcsnicmp(parent, child, pl) != 0)
        return FALSE;
    if (cl == pl)
        return TRUE;
    return (child[pl] == L'\\' || child[pl] == L'/');
}

/* ============================ 交互输入小工具 ============================ */

#define LINE_OK        0
#define LINE_EOF    (-1)
#define LINE_TOOLONG (-2)

/* 从控制台读一行原始字节，按本地代码页（中文系统即 GBK）转成宽字符。
 * 返回值：LINE_OK 成功（可能是空行）；LINE_EOF 输入流结束（重定向 / 非交互）；
 *         LINE_TOOLONG 该行超出缓冲，已丢弃并吃掉剩余字节。 */
static int readLineRaw(const char *prompt, WCHAR *out, size_t cap) {
    char raw[PATH_BUF_MAX];
    size_t len;
    int n;

    if (out == NULL || cap == 0)
        return LINE_EOF;
    out[0] = 0;

    if (prompt != NULL) {
        printf("%s", prompt);
        fflush(stdout);          /* 提示语先出去，再等输入 */
    }

    if (fgets(raw, (int) sizeof(raw), stdin) == NULL)
        return LINE_EOF;

    len = strlen(raw);
    if (len > 0 && raw[len - 1] != '\n') {
        /* 没读到换行说明这一行超长：把剩下的吃掉，否则会串进下一次输入 */
        int c;

        while ((c = getchar()) != EOF && c != '\n') {
        }
        if (c == EOF)
            return LINE_EOF;
        return LINE_TOOLONG;
    }
    while (len > 0 && (raw[len - 1] == '\n' || raw[len - 1] == '\r'))
        raw[--len] = 0;

    if (len > 0) {
        n = MultiByteToWideChar(CP_ACP, 0, raw, (int) len, NULL, 0);
        if (n <= 0 || (size_t) n >= cap)
            return LINE_TOOLONG;
        MultiByteToWideChar(CP_ACP, 0, raw, (int) len, out, n);
        out[n] = 0;
    }
    return LINE_OK;
}

/* 读一行，超长时提示并重试；输入流结束返回 FALSE */
static BOOL readLineRetry(const char *prompt, WCHAR *out, size_t cap) {
    for (;;) {
        int r = readLineRaw(prompt, out, cap);

        if (r == LINE_OK)
            return TRUE;
        if (r == LINE_EOF)
            return FALSE;
        printf("  [提示] 输入过长（单行上限 %d 字符），请重新输入。\n", (int) cap - 1);
    }
}

/* 读一个 1..max 的序号。
 * 返回 1..max = 选中；0 = 空行，调用方按「放弃」处理；-1 = 输入非法，调用方可提示重试。 */
static int readIndex(const char *prompt, int max) {
    WCHAR line[64];
    WCHAR *p;
    WCHAR *end = NULL;
    long v;

    if (!readLineRetry(prompt, line, 64))
        return 0;
    p = trimW(line);
    if (*p == 0)
        return 0;
    v = wcstol(p, &end, 10);
    if (end == p)
        return -1;
    while (*end == L' ' || *end == L'\t')
        end++;
    if (*end != 0)
        return -1;
    if (v < 1 || v > (long) max)
        return -1;
    return (int) v;
}

/* ================================ 配置读取 =============================== */

/* 文件是否存在（且不是目录） */
static BOOL fileExistsW(const WCHAR *path) {
    DWORD attr = GetFileAttributesW(path);

    return (attr != INVALID_FILE_ATTRIBUTES) && ((attr & FILE_ATTRIBUTE_DIRECTORY) == 0);
}

/* 读取 ini。为兼容中文路径，这里不用 GetPrivateProfileString，而是自己整读后
 * 按本机 ANSI（中文系统即 GBK）转成宽字符再逐行解析。
 * 前提：ini 必须是 ANSI —— 本程序自己写 ini 就是 ANSI，
 * 所以「删掉 ini 重新走向导」不会碰到编码不一致的问题。 */
static BOOL loadConfig(const WCHAR *iniPath) {
    HANDLE h;
    LARGE_INTEGER size;
    BYTE *raw;
    DWORD got = 0;
    WCHAR *text = NULL;
    WCHAR *line;
    BOOL inSection = FALSE;
    BOOL hasSerial = FALSE;
    BOOL hasSource = FALSE;
    BOOL hasBackup = FALSE;

    h = CreateFileW(iniPath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                    NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        reportError("打开配置文件失败", iniPath);
        return FALSE;
    }
    if (!GetFileSizeEx(h, &size) || size.QuadPart <= 0 || size.QuadPart > 1024 * 1024) {
        CloseHandle(h);
        printf("  [错误] 配置文件为空或过大（上限 1MB）：%s\n", toAnsi(iniPath));
        return FALSE;
    }

    raw = (BYTE *) malloc((size_t) size.QuadPart + 2);
    if (raw == NULL) {
        CloseHandle(h);
        printf("  [错误] 内存不足\n");
        return FALSE;
    }
    if (!ReadFile(h, raw, (DWORD) size.QuadPart, &got, NULL)) {
        CloseHandle(h);
        free(raw);
        reportError("读取配置文件失败", iniPath);
        return FALSE;
    }
    CloseHandle(h);
    raw[got] = 0;
    raw[got + 1] = 0;

    /* 整文件一次性按 ANSI（GBK）转成宽字符，不做 BOM / UTF-8 / UTF-16 探测 */
    {
        int n = MultiByteToWideChar(CP_ACP, 0, (const char *) raw, (int) got, NULL, 0);

        if (n <= 0) {
            free(raw);
            printf("  [错误] 配置文件不是有效的 ANSI 文本：%s\n", toAnsi(iniPath));
            return FALSE;
        }
        text = (WCHAR *) malloc(((size_t) n + 1) * sizeof(WCHAR));
        if (text == NULL) {
            free(raw);
            printf("  [错误] 内存不足\n");
            return FALSE;
        }
        MultiByteToWideChar(CP_ACP, 0, (const char *) raw, (int) got, text, n);
        text[n] = 0;
    }
    free(raw);

    /* 逐行解析：只认 [backup] 段里的 key = value */
    line = text;
    while (line != NULL && *line != 0) {
        WCHAR *eol = wcschr(line, L'\n');
        WCHAR *p;

        if (eol != NULL)
            *eol = 0;
        p = trimW(line);

        if (*p == L'[') {
            WCHAR *end = wcschr(p, L']');

            if (end != NULL)
                *end = 0;
            inSection = (_wcsicmp(trimW(p + 1), L"backup") == 0);
        } else if (inSection && *p != 0 && *p != L';' && *p != L'#') {
            WCHAR *eq = wcschr(p, L'=');

            if (eq != NULL) {
                WCHAR *key;
                WCHAR *val;
                size_t vl;

                *eq = 0;
                key = trimW(p);
                val = trimW(eq + 1);
                vl = wcslen(val);
                /* 允许用引号包住路径，方便写带空格的值 */
                if (vl >= 2 && val[0] == L'"' && val[vl - 1] == L'"') {
                    val[vl - 1] = 0;
                    val++;
                }
                if (_wcsicmp(key, L"HardwareSerial") == 0) {
                    wcsncpy(g_hwSerial, val, 127);
                    g_hwSerial[127] = 0;
                    hasSerial = (g_hwSerial[0] != 0);
                    if (!hasSerial)
                        printf("  [警告] HardwareSerial 为空，认不出目标盘\n");
                } else if (_wcsicmp(key, L"SourceDir") == 0) {
                    wcsncpy(g_sourceDir, val, PATH_BUF_MAX - 1);
                    g_sourceDir[PATH_BUF_MAX - 1] = 0;
                    normalizePath(g_sourceDir);
                    hasSource = (g_sourceDir[0] != 0);
                } else if (_wcsicmp(key, L"BackupDir") == 0) {
                    wcsncpy(g_backupDir, val, PATH_BUF_MAX - 1);
                    g_backupDir[PATH_BUF_MAX - 1] = 0;
                    normalizePath(g_backupDir);
                    hasBackup = (g_backupDir[0] != 0);
                }
            }
        }
        line = (eol != NULL) ? eol + 1 : NULL;
    }
    free(text);

    if (!hasSerial) {
        printf("  [错误] 配置项 HardwareSerial 缺失或为空（U 盘的硬件序列号）\n");
        printf("         想重新设置：删掉 usbBackup.ini，再双击 exe 走一遍向导。\n");
        return FALSE;
    }
    if (!hasSource) {
        printf("  [错误] 配置项 SourceDir 缺失（电脑侧源文件夹绝对路径）\n");
        return FALSE;
    }
    if (!hasBackup) {
        printf("  [错误] 配置项 BackupDir 缺失（U 盘上的备份目录）\n");
        return FALSE;
    }
    return TRUE;
}

/* ============================ 驱动器 / 序列号 ============================ */

/* 取程序自身所在目录（不含末尾反斜杠） */
static BOOL getExeDir(WCHAR *dir) {
    WCHAR path[PATH_BUF_MAX];
    DWORD n = GetModuleFileNameW(NULL, path, PATH_BUF_MAX);
    WCHAR *p;

    if (n == 0 || n >= PATH_BUF_MAX)
        return FALSE;
    p = wcsrchr(path, L'\\');
    if (p == NULL)
        return FALSE;
    *p = 0;
    wcscpy(dir, path);
    return TRUE;
}

/* 驱动器类型的中文名 */
static const char *driveTypeName(UINT type) {
    switch (type) {
        case DRIVE_REMOVABLE: return "可移动";
        case DRIVE_FIXED:     return "本地";
        case DRIVE_REMOTE:    return "网络";
        case DRIVE_CDROM:     return "光驱";
        case DRIVE_RAMDISK:   return "内存盘";
        default:              return "未知";
    }
}

/* 读硬件序列号（设备层序列号，不是卷序列号）。取法见文件头【U 盘序列号怎么取】b。
 * 不需要管理员权限，但个别读卡器 / 光驱 / 虚拟盘没有这个属性，取不到就返回 FALSE。 */
static BOOL getHardwareSerial(WCHAR driveLetter, WCHAR *out, size_t cap) {
    WCHAR dev[8];
    HANDLE h;
    STORAGE_PROPERTY_QUERY query;
    BYTE buf[1024];
    DWORD returned = 0;
    STORAGE_DEVICE_DESCRIPTOR *desc;
    const char *serialText;
    size_t n;
    int wlen;

    if (cap == 0)
        return FALSE;
    out[0] = 0;

    dev[0] = L'\\';
    dev[1] = L'\\';
    dev[2] = L'.';
    dev[3] = L'\\';
    dev[4] = driveLetter;
    dev[5] = L':';
    dev[6] = 0;

    /* 卷设备只查询属性，所以 dwDesiredAccess 给 0，免管理员 */
    h = CreateFileW(dev, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                    OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return FALSE;

    ZeroMemory(&query, sizeof(query));
    query.PropertyId = StorageDeviceProperty;
    query.QueryType = PropertyStandardQuery;
    ZeroMemory(buf, sizeof(buf));

    if (!DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &query, sizeof(query),
                         buf, sizeof(buf), &returned, NULL)) {
        CloseHandle(h);
        return FALSE;
    }
    CloseHandle(h);

    if (returned < sizeof(STORAGE_DEVICE_DESCRIPTOR))
        return FALSE;
    desc = (STORAGE_DEVICE_DESCRIPTOR *) buf;
    if (desc->SerialNumberOffset == 0 || desc->SerialNumberOffset >= returned)
        return FALSE;

    serialText = (const char *) buf + desc->SerialNumberOffset;
    n = strnlen(serialText, returned - desc->SerialNumberOffset);
    /* 有的是右对齐带前导空格（如 "            WN945894"），有的尾巴带空格 / 换行，
     * 头尾都得削掉，否则写进 ini 的值和下次读出来的对不上，认盘会失败。 */
    while (n > 0 && (serialText[n - 1] == ' ' || serialText[n - 1] == '\t' ||
                     serialText[n - 1] == '\r' || serialText[n - 1] == '\n'))
        n--;
    while (n > 0 && (*serialText == ' ' || *serialText == '\t' ||
                     *serialText == '\r' || *serialText == '\n')) {
        serialText++;
        n--;
    }
    if (n == 0)
        return FALSE;

    wlen = MultiByteToWideChar(CP_ACP, 0, serialText, (int) n, out, (int) cap - 1);
    if (wlen <= 0) {
        out[0] = 0;
        return FALSE;
    }
    out[wlen] = 0;
    return TRUE;
}

/* 该盘是否读到了可用的硬件序列号（取不到时 hwSerial 是 "-"） */
static BOOL hasSerialText(const WCHAR *sn) {
    return (sn != NULL && sn[0] != 0 && wcscmp(sn, L"-") != 0);
}

/* list[self] 的硬件序列号是否和表里另一个盘相同（= 同一块物理盘的不同分区）。
 * 分区之间只靠硬件序列号分不开，这种盘不能用来认盘。 */
static BOOL serialSharedByOther(const DriveInfo *list, int n, int self) {
    int j;

    if (!hasSerialText(list[self].hwSerial))
        return FALSE;
    for (j = 0; j < n; j++) {
        if (j != self && hasSerialText(list[j].hwSerial) &&
            _wcsicmp(list[j].hwSerial, list[self].hwSerial) == 0)
            return TRUE;
    }
    return FALSE;
}

/* 收集本机所有「能读到卷信息」的逻辑盘。
 * 空光驱、空读卡器、需要凭据的网络盘、BitLocker 锁定的盘读不到卷信息，直接跳过。
 * 卷标一律不显示（多半是空的，没有参考价值），只用硬件序列号认盘。 */
static int collectDrives(DriveInfo *list, int cap) {
    DWORD mask = GetLogicalDrives();
    int n = 0;
    int i;

    for (i = 0; i < MAX_DRIVES && n < cap; i++) {
        WCHAR root[4];
        WCHAR hw[128];
        UINT type;
        DriveInfo *d;
        ULARGE_INTEGER avail;
        ULARGE_INTEGER total;

        if ((mask & (1u << i)) == 0)
            continue;
        root[0] = (WCHAR) (L'A' + i);
        root[1] = L':';
        root[2] = L'\\';
        root[3] = 0;

        type = GetDriveTypeW(root);
        if (type == DRIVE_UNKNOWN || type == DRIVE_NO_ROOT_DIR)
            continue;
        /* 只要卷信息读得到就说明「有盘、能访问」，卷标 / 序列号都不要 */
        if (!GetVolumeInformationW(root, NULL, 0, NULL, NULL, NULL, NULL, 0))
            continue;

        d = &list[n];
        ZeroMemory(d, sizeof(*d));
        wcscpy(d->root, root);
        d->type = type;

        if (getHardwareSerial(root[0], hw, 128) && hw[0] != 0)
            wcscpy(d->hwSerial, hw);
        else
            wcscpy(d->hwSerial, L"-");

        avail.QuadPart = 0;
        total.QuadPart = 0;
        if (GetDiskFreeSpaceExW(root, &avail, &total, NULL)) {
            d->availGb = (double) avail.QuadPart / (1024.0 * 1024.0 * 1024.0);
            d->totalGb = (double) total.QuadPart / (1024.0 * 1024.0 * 1024.0);
        }
        n++;
    }
    return n;
}

/* 把盘列表打成带序号的表（不显示卷标） */
static void printDriveTable(const DriveInfo *list, int n) {
    int i;
    int sharedCount = 0;

    printf("\n 序号  盘符  类型    容量(可用/总)      硬件序列号\n");
    printf(" ----  ----  ------  ------------------  --------------------\n");
    for (i = 0; i < n; i++) {
        BOOL shared = serialSharedByOther(list, n, i);

        printf("%5d  %-4s  %-6s  %7.1f / %-7.1f GB  %s%s\n",
               i + 1, toAnsi(list[i].root), driveTypeName(list[i].type),
               list[i].availGb, list[i].totalGb, toAnsi(list[i].hwSerial),
               shared ? "  (*)" : "");
        if (shared)
            sharedCount++;
    }
    printf("\n 说明：硬件序列号显示为 - 的盘读不到序列号（虚拟盘 / 读卡器 / 光驱常见），\n");
    printf("       这种盘没法用来认盘，请不要选。\n");
    if (sharedCount > 0)
        printf("       带 (*) 的盘和表里另一个盘是同一块物理磁盘的不同分区，共用同一个硬件序列号，\n"
               "       只靠序列号分不清往哪个分区写，这种盘也不能选。\n");
}

/* 按硬件序列号查找目标盘的结果 */
#define FIND_NOTFOUND   0
#define FIND_OK         1
#define FIND_AMBIGUOUS  2    /* 多个分区共用同一序列号，分不清 */

/* 按硬件序列号查找目标盘。
 * 第一轮只找可移动盘（U 盘 / 读卡器）；找不到再第二轮找本地盘
 * （不少移动硬盘会被识别成 DRIVE_FIXED，不放开这一轮就找不到）。
 * 命中后输出盘符根路径（如 "E:\"），并通过 isFixedOut 告知是不是本地盘。
 * 若发现两个以上分区序列号相同，返回 FIND_AMBIGUOUS，宁可不动手也不写错盘。 */
static int findTargetByHwSerial(WCHAR *rootOut, BOOL *isFixedOut) {
    DWORD mask = GetLogicalDrives();
    WCHAR firstRoot[8];
    WCHAR otherRoot[8];
    int hits = 0;
    BOOL firstFixed = FALSE;
    int pass;
    int i;

    firstRoot[0] = 0;
    otherRoot[0] = 0;

    printf("正在按硬件序列号 %s 查找目标盘...\n", toAnsi(g_hwSerial));
    for (pass = 0; pass < 2; pass++) {
        for (i = 0; i < MAX_DRIVES; i++) {
            WCHAR root[4];
            WCHAR hw[128];
            UINT type;

            if ((mask & (1u << i)) == 0)
                continue;
            root[0] = (WCHAR) (L'A' + i);
            root[1] = L':';
            root[2] = L'\\';
            root[3] = 0;

            type = GetDriveTypeW(root);
            if (pass == 0 && type != DRIVE_REMOVABLE)
                continue;
            if (pass == 1 && type != DRIVE_FIXED)
                continue;

            /* 读不到序列号的盘（空读卡器 / 虚拟盘 / 光驱）跳过 */
            if (!getHardwareSerial(root[0], hw, 128) || hw[0] == 0)
                continue;

            printf("  %s %s  硬件序列号 %s\n",
                   driveTypeName(type), toAnsi(root), toAnsi(hw));
            if (_wcsicmp(hw, g_hwSerial) != 0)
                continue;

            hits++;
            if (hits == 1) {
                wcscpy(firstRoot, root);
                firstFixed = (type == DRIVE_FIXED);
            } else if (hits == 2) {
                wcscpy(otherRoot, root);
            }
        }
    }

    if (hits == 1) {
        wcscpy(rootOut, firstRoot);
        *isFixedOut = firstFixed;
        return FIND_OK;
    }
    if (hits > 1) {
        printf("\n  [警告] 有 %d 个盘的硬件序列号都是 %s：%s、%s ...\n",
               hits, toAnsi(g_hwSerial), toAnsi(firstRoot), toAnsi(otherRoot));
        return FIND_AMBIGUOUS;
    }
    return FIND_NOTFOUND;
}

/* =============================== 写配置文件 ============================== */

/* 追加一段窄字符串（中文按源码的 GBK 字节原样进缓冲） */
static BOOL appendText(char *buf, size_t cap, size_t *pos, const char *text) {
    size_t len = strlen(text);

    if (*pos + len + 1 > cap)
        return FALSE;
    memcpy(buf + *pos, text, len);
    *pos += len;
    buf[*pos] = 0;
    return TRUE;
}

/* 追加一个宽字符串（路径），按本地代码页转成窄字符 */
static BOOL appendWide(char *buf, size_t cap, size_t *pos, const WCHAR *text) {
    int n = WideCharToMultiByte(CP_ACP, 0, text, -1, buf + *pos, (int) (cap - *pos), NULL, NULL);

    if (n <= 0)
        return FALSE;
    *pos += (size_t) (n - 1);
    return TRUE;
}

/* 把向导里选好的三项生成 usbBackup.ini
 * 文件里只留一行注释，够用就行：需要重新配置就删掉它。
 * 注意：中文只写在窄字符串常量里，不用 L"中文"，否则 GCC 按 UTF-8 解源码时会报
 *       converting to execution character set: Illegal byte sequence。 */
static BOOL writeIni(const WCHAR *iniPath, const DriveInfo *drv,
                     const WCHAR *srcDir, const WCHAR *backupRel) {
    char body[PATH_BUF_MAX * 2 + 1024];   /* 两条路径 + 一行注释，够用 */
    size_t pos = 0;
    HANDLE h;
    DWORD written = 0;
    BOOL ok;

    body[0] = 0;

    if (!appendText(body, sizeof(body), &pos,
                    "; 需要重新配置时，删掉本文件后再运行 usbBackup.exe\r\n"
                    "[backup]\r\n"
                    "HardwareSerial=")
        || !appendWide(body, sizeof(body), &pos, drv->hwSerial)
        || !appendText(body, sizeof(body), &pos, "\r\nSourceDir=")
        || !appendWide(body, sizeof(body), &pos, srcDir)
        || !appendText(body, sizeof(body), &pos, "\r\nBackupDir=")
        || !appendWide(body, sizeof(body), &pos, backupRel)
        || !appendText(body, sizeof(body), &pos, "\r\n")) {
        printf("  [错误] 配置内容过长，写不进去\n");
        return FALSE;
    }

    h = CreateFileW(iniPath, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                    FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        reportError("创建配置文件失败", iniPath);
        return FALSE;
    }
    /* body 里已经是本地代码页的字节，原样落盘即可 */
    ok = WriteFile(h, body, (DWORD) pos, &written, NULL) && written == (DWORD) pos;
    if (!ok)
        reportError("写入配置文件失败", iniPath);
    CloseHandle(h);
    return ok;
}

/* =============================== 设置向导 =============================== */

/* 没有 usbBackup.ini 时走这里：选盘 -> 输入源文件夹 -> 输入备份目录 -> 写 ini。
 * 返回 TRUE 表示配置已生成（此时 *startBackup 表示用户是否要立刻备份）；
 * 返回 FALSE 表示用户放弃或配置写不了，程序应退出。 */
static BOOL runSetupWizard(const WCHAR *iniPath, BOOL *startBackup) {
    DriveInfo drives[MAX_DRIVES];
    DriveInfo *drv;
    int n;
    int choice;
    WCHAR srcDir[PATH_BUF_MAX];
    WCHAR backupRel[PATH_BUF_MAX];
    WCHAR backupFull[PATH_BUF_MAX];
    WCHAR defBackup[PATH_BUF_MAX];
    WCHAR ans[64];
    const WCHAR *leaf;
    DWORD attr;
    BOOL emptyLine;

    *startBackup = FALSE;

    printf("\n----------------------------------------------------------------\n");
    printf("  没有找到配置文件，先做一次设置（只做一次，以后双击直接备份）\n");
    printf("----------------------------------------------------------------\n");

    /* ---------------- 1/3 选盘 ---------------- */
    n = collectDrives(drives, MAX_DRIVES);
    if (n == 0) {
        printf("\n  [错误] 本机没有可读取的逻辑盘，无法继续。\n");
        return FALSE;
    }

    printf("\n[1/3] 选择要备份到哪个盘（U 盘 / 移动硬盘）\n");
    printDriveTable(drives, n);

    printf("\n按数字键选择序号（1-%d），直接回车放弃设置。\n", n);
    for (;;) {
        choice = readIndex("\n  请输入序号：", n);
        if (choice == 0) {
            printf("\n已退出设置，没有生成配置文件。\n");
            return FALSE;
        }
        if (choice < 0) {
            printf("  [提示] 请输入 1 到 %d 之间的数字。\n", n);
            continue;
        }
        drv = &drives[choice - 1];
        /* 没有硬件序列号的盘认不住，直接不让选 */
        if (!hasSerialText(drv->hwSerial)) {
            printf("  [提示] 这个盘读不到硬件序列号，没法用它认盘，请换一个。\n");
            continue;
        }
        /* 同一块物理盘的两个分区序列号相同，选哪个都分不清，也不让选 */
        if (serialSharedByOther(drives, n, choice - 1)) {
            printf("  [提示] %s 和表里另一块盘是同一块物理磁盘的不同分区，硬件序列号相同，\n"
                   "         以后插上时分不清该往哪个分区写，请换一个独占整块磁盘的 U 盘。\n",
                   toAnsi(drv->root));
            continue;
        }
        /* 光驱 / 网络盘一般写不进去，给一次确认机会 */
        if (drv->type == DRIVE_CDROM || drv->type == DRIVE_REMOTE) {
            printf("  [提示] %s 是%s，通常无法写入。仍要选它吗？[y/N]：",
                   toAnsi(drv->root), driveTypeName(drv->type));
            if (!readLineRetry("", ans, 64))
                return FALSE;
            if (ans[0] != L'y' && ans[0] != L'Y')
                continue;
        }
        break;
    }

    /* ---------------- 2/3 源文件夹 ---------------- */
    printf("\n[2/3] 输入电脑上要备份的文件夹（绝对路径）\n");
    printf("  例如：D:\\MyData        C:\\Users\\你的用户名\\Documents\n");
    printf("  输入 q 回车可放弃设置。\n");

    for (;;) {
        if (!readLineRetry("\n  源文件夹：", srcDir, PATH_BUF_MAX))
            return FALSE;
        normalizePath(srcDir);

        emptyLine = (srcDir[0] == 0);
        if (emptyLine) {
            printf("  [提示] 不能为空，请重新输入。\n");
            continue;
        }
        if ((srcDir[0] == L'q' || srcDir[0] == L'Q') && srcDir[1] == 0) {
            printf("\n已退出设置，没有生成配置文件。\n");
            return FALSE;
        }
        if (srcDir[1] != L':') {
            printf("  [提示] 请写带盘符的绝对路径，例如 D:\\MyData。\n");
            continue;
        }
        attr = GetFileAttributesW(srcDir);
        if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            printf("  [提示] 这个文件夹不存在或不是文件夹：%s\n", toAnsi(srcDir));
            continue;
        }
        if (_wcsnicmp(srcDir, drv->root, 2) == 0) {
            printf("  [提示] 源文件夹就在目标盘 %s 上，备份到自己没有意义，请换一个。\n",
                   toAnsi(drv->root));
            continue;
        }
        break;
    }

    /* ---------------- 3/3 备份目录 ---------------- */
    leaf = wcsrchr(srcDir, L'\\');
    if (leaf == NULL || leaf[1] == 0)
        leaf = L"MyData";
    else
        leaf++;
    _snwprintf(defBackup, PATH_BUF_MAX, L"\\usbBackup\\%ls", leaf);
    defBackup[PATH_BUF_MAX - 1] = 0;

    printf("\n[3/3] 输入目标盘上的备份目录\n");
    printf("  写相对盘根的路径，换盘符 / 换电脑都不用改。默认 %s\n", toAnsi(defBackup));

    for (;;) {
        if (!readLineRetry("\n  备份目录（回车用默认）：", backupRel, PATH_BUF_MAX))
            return FALSE;
        normalizePath(backupRel);
        if (backupRel[0] == 0)
            wcscpy(backupRel, defBackup);

        if (backupRel[1] == L':') {
            /* 绝对路径：必须落在刚选的盘上，否则会备到别处 */
            if (_wcsnicmp(backupRel, drv->root, 2) != 0) {
                printf("  [提示] 绝对路径必须落在所选盘 %s 上，请重新输入。\n",
                       toAnsi(drv->root));
                continue;
            }
            wcscpy(backupFull, backupRel);
        } else {
            if (!pathJoin(backupFull, drv->root, backupRel)) {
                printf("  [提示] 路径过长，请重新输入。\n");
                continue;
            }
            normalizePath(backupFull);
        }
        if (wcscmp(backupFull, drv->root) == 0) {
            printf("  [提示] 备份目录不能就是盘根目录本身，请指定一个子目录。\n");
            continue;
        }
        break;
    }

    /* ---------------- 摘要 + 落盘 ---------------- */
    printf("\n----------------------------------------------------------------\n");
    printf("  请确认设置：\n");
    printf("    目标盘    ：%s  [%s]\n",
           toAnsi(drv->root), driveTypeName(drv->type));
    printf("    硬件序列号：%s\n", toAnsi(drv->hwSerial));
    printf("    源文件夹  ：%s\n", toAnsi(srcDir));
    printf("    备份目录  ：%s\n", toAnsi(backupFull));
    printf("    可用空间  ：%.2f GB / 共 %.2f GB\n", drv->availGb, drv->totalGb);
    printf("----------------------------------------------------------------\n");

    if (!writeIni(iniPath, drv, srcDir, backupRel)) {
        printf("\n  [错误] 配置文件写不进去。请把 exe 放在可写的位置（U 盘根、桌面、D 盘等）\n");
        printf("         后重新运行；放在 Program Files 下需要管理员权限。\n");
        return FALSE;
    }
    printf("\n配置已保存：%s\n", toAnsi(iniPath));

    if (!readLineRetry("\n现在开始备份吗？[Y/n]：", ans, 64))
        return TRUE;      /* 没有交互能力（重定向）就按默认继续 */
    if (ans[0] == L'n' || ans[0] == L'N') {
        printf("\n已保存设置，本次未执行备份。下次双击 exe 会直接开始备份。\n");
        return TRUE;
    }
    *startBackup = TRUE;
    return TRUE;
}

/* =============================== 备份核心 =============================== */

/* 把源文件的 创建/访问/最后修改 时间同步到目标文件，
 * 否则下次比对会因为复制刷新了时间戳而误判成「已变更」 */
static BOOL applyTimestamps(const WCHAR *dstPath, const WIN32_FIND_DATAW *src) {
    HANDLE h;
    FILETIME ftCreate = src->ftCreationTime;
    FILETIME ftAccess = src->ftLastAccessTime;
    FILETIME ftWrite = src->ftLastWriteTime;
    BOOL ok;

    h = CreateFileW(dstPath, FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE,
                    NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return FALSE;
    ok = SetFileTime(h, &ftCreate, &ftAccess, &ftWrite);
    CloseHandle(h);
    return ok;
}

/* 最后修改时间是否算「同一个版本」：差在 8 秒以内就算同一个版本（FILETIME 单位 100ns）。
 * 为什么不用精确比对：FAT/FAT32 的时间戳只有 2 秒精度还会四舍五入，exFAT 是 10 毫秒，
 * 把源时间戳写进 U 盘后读回来必然对不上，没变的文件会被反复判成「更新」。
 * 8 秒远大于任何文件系统的舍入误差（最多 2 秒），又不会大到漏掉正常改动。
 * 代价：源文件在上次备份后 8 秒内又被改动的话，这一次可能被判成一致。 */
static BOOL sameWriteTime(const FILETIME *a, const FILETIME *b) {
    ULARGE_INTEGER ua;
    ULARGE_INTEGER ub;
    ULONGLONG diff;

    ua.LowPart = a->dwLowDateTime;
    ua.HighPart = a->dwHighDateTime;
    ub.LowPart = b->dwLowDateTime;
    ub.HighPart = b->dwHighDateTime;
    diff = (ua.QuadPart > ub.QuadPart) ? (ua.QuadPart - ub.QuadPart)
                                       : (ub.QuadPart - ua.QuadPart);
    return diff <= 80000000ULL;
}

/* 明细行打印（超过上限后只提示一次，避免控制台缓冲被打满） */
static void printDetail(const char *tag, const WCHAR *path) {
    printf("  [%s] %s\n", tag, toAnsi(path));
    g_detailPrinted++;
}

/* 处理单个文件：比对 -> 复制 -> 同步时间戳 */
static void processFile(const WCHAR *srcPath, const WCHAR *dstPath,
                        const WIN32_FIND_DATAW *srcFind, BackupStat *st) {
    WIN32_FILE_ATTRIBUTE_DATA dstInfo;
    BOOL dstExists;
    BOOL isNew;

    st->scanned++;

    /* 读目标文件属性；读不到通常是「不存在」，也可能是权限问题，下面按不存在处理 */
    dstExists = GetFileAttributesExW(dstPath, GetFileExInfoStandard, &dstInfo);
    if (dstExists && (dstInfo.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
        printf("  [错误] 目标位置已存在同名文件夹，无法写入文件：%s\n", toAnsi(dstPath));
        st->failed++;
        g_abort = TRUE;
        return;
    }

    if (!dstExists) {
        isNew = TRUE;                       /* 新增 */
    } else if (dstInfo.nFileSizeHigh != srcFind->nFileSizeHigh ||
               dstInfo.nFileSizeLow != srcFind->nFileSizeLow ||
               !sameWriteTime(&dstInfo.ftLastWriteTime, &srcFind->ftLastWriteTime)) {
        isNew = FALSE;                      /* 大小或最后修改时间不一致 -> 更新 */
    } else {
        st->skipped++;                      /* 完全一致 -> 跳过，不读内容也不算哈希 */
        return;
    }

    /* 目标文件是只读的话，覆盖会失败，先去掉只读属性 */
    if (dstExists && (dstInfo.dwFileAttributes & FILE_ATTRIBUTE_READONLY))
        SetFileAttributesW(dstPath, dstInfo.dwFileAttributes & ~FILE_ATTRIBUTE_READONLY);

    /* 目标父目录可能还不存在，先建出来 */
    {
        WCHAR parent[PATH_BUF_MAX];
        WCHAR *slash;

        wcscpy(parent, dstPath);
        slash = wcsrchr(parent, L'\\');
        if (slash != NULL && slash != parent) {
            *slash = 0;
            if (!ensureDir(parent)) {
                reportError("创建目标目录失败", parent);
                st->failed++;
                g_abort = TRUE;
                return;
            }
        }
    }

    /* FALSE = 允许覆盖；失败就按需求「捕获错误并停止程序」 */
    if (!CopyFileW(srcPath, dstPath, FALSE)) {
        DWORD err = GetLastError();

        SetLastError(err);
        reportError("复制文件失败", srcPath);
        if (err == ERROR_DISK_FULL || err == ERROR_HANDLE_DISK_FULL)
            printf("         原因：U 盘剩余空间不足，请清理后重试\n");
        else if (err == ERROR_SHARING_VIOLATION || err == ERROR_LOCK_VIOLATION)
            printf("         原因：源文件正被其它程序占用（被打开或写入中）\n");
        else if (err == ERROR_ACCESS_DENIED)
            printf("         原因：权限不足，请用管理员身份运行或检查文件只读属性\n");
        else if (err == ERROR_FILENAME_EXCED_RANGE || err == ERROR_PATH_NOT_FOUND)
            printf("         原因：路径过长或中间目录异常\n");
        st->failed++;
        g_abort = TRUE;
        return;
    }

    if (!applyTimestamps(dstPath, srcFind)) {
        reportError("同步文件时间戳失败", dstPath);
        st->failed++;
        g_abort = TRUE;
        return;
    }

    printDetail(isNew ? "新增" : "更新", srcPath);
    if (isNew)
        st->added++;
    else
        st->updated++;
}

/* 递归遍历源目录：先把目录结构镜像到 U 盘，再逐个文件比对 */
static void scanDir(const WCHAR *srcDir, const WCHAR *dstDir, int depth, BackupStat *st) {
    WCHAR pattern[PATH_BUF_MAX];
    WIN32_FIND_DATAW fd;
    HANDLE hFind;

    if (g_abort)
        return;
    if (!pathJoin(pattern, srcDir, L"*")) {
        printf("  [错误] 路径过长（上限 %d 字符）：%s\n", PATH_BUF_MAX, toAnsi(srcDir));
        st->failed++;
        g_abort = TRUE;
        return;
    }

    hFind = FindFirstFileW(pattern, &fd);
    if (hFind == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();

        if (err == ERROR_FILE_NOT_FOUND)
            return;                 /* 空目录，不是错误 */
        SetLastError(err);
        reportError("读取目录失败", srcDir);
        st->failed++;
        g_abort = TRUE;
        return;
    }

    do {
        WCHAR srcPath[PATH_BUF_MAX];
        WCHAR dstPath[PATH_BUF_MAX];

        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0)
            continue;

        if (!pathJoin(srcPath, srcDir, fd.cFileName) ||
            !pathJoin(dstPath, dstDir, fd.cFileName)) {
            printf("  [错误] 路径过长（上限 %d 字符），已停止：%s\n",
                   PATH_BUF_MAX, toAnsi(fd.cFileName));
            st->failed++;
            g_abort = TRUE;
            break;
        }

        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            /* 不跟随符号链接 / 目录联接，避免绕圈或备份到别处 */
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
                printDetail("跳过-目录链接", srcPath);
                continue;
            }
            if (!ensureDir(dstPath)) {
                reportError("创建目标子目录失败", dstPath);
                st->failed++;
                g_abort = TRUE;
                break;
            }
            scanDir(srcPath, dstPath, depth + 1, st);
        } else {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
                printDetail("跳过-文件链接", srcPath);
                continue;
            }
            processFile(srcPath, dstPath, &fd, st);
        }
    } while (FindNextFileW(hFind, &fd));

    FindClose(hFind);
}

/* ================================= main ================================ */

/* 双击运行结束时窗口会立刻关闭，统一在这里停一下等按键。
 * 这里刻意不用 system("pause")：当 stdout 被重定向（例如 usbBackup.exe > log.txt）
 * 时，system 启动的 cmd 会让 CRT 缓冲里尚未落地的输出整段丢掉，日志变成空文件；
 * 用 getchar() 没这个问题，而且 stdin 已经结束（管道 / 重定向 / 被脚本驱动）时会
 * 立即返回 EOF，不会把批处理卡住。 */
static void pauseBeforeExit(void) {
    printf("\n按回车键退出...\n");
    fflush(stdout);
    (void) getchar();
}

int main(int argc, char *argv[]) {
    BackupStat st;
    ULONGLONG startTick;
    ULONGLONG costTick;
    WCHAR exeDir[PATH_BUF_MAX];
    WCHAR iniPath[PATH_BUF_MAX];
    WCHAR driveRoot[8];
    WCHAR backupRoot[PATH_BUF_MAX];
    BOOL startBackup = TRUE;
    BOOL targetIsFixed = FALSE;
    int rc = 1;

    (void) argc;    /* 本程序不接受命令行参数，全部收进设置向导 */
    (void) argv;

    ZeroMemory(&st, sizeof(st));

    SetConsoleTitleA("U 盘文件备份");
    printf("================================================================\n");
    printf("   U 盘文件备份工具 —— 按硬件序列号锁定目标 U 盘\n");
    printf("================================================================\n");
    printNow("启动时间：");

    /* ---------------- 定位配置文件 ---------------- */
    if (!getExeDir(exeDir) || !pathJoin(iniPath, exeDir, L"usbBackup.ini")) {
        printf("\n  [错误] 无法定位程序所在目录\n");
        goto done;
    }

    /* ---------------- 没有配置就先做一次设置 ---------------- */
    if (!fileExistsW(iniPath)) {
        if (!runSetupWizard(iniPath, &startBackup))
            goto done;
        if (!startBackup) {
            rc = 0;
            goto done;
        }
    }

    printf("\n配置文件：%s\n", toAnsi(iniPath));
    if (!loadConfig(iniPath)) {
        printf("\n读取配置失败，程序退出。\n");
        goto done;
    }

    /* ---------------- 校验源文件夹 ---------------- */
    {
        DWORD attr = GetFileAttributesW(g_sourceDir);

        if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            printf("  [错误] 源文件夹不存在或不是文件夹：%s\n", toAnsi(g_sourceDir));
            goto done;
        }
    }

    /* ---------------- 找目标盘 ---------------- */
    {
        int found = findTargetByHwSerial(driveRoot, &targetIsFixed);

        if (found != FIND_OK) {
            if (found == FIND_AMBIGUOUS) {
                printf("         同一块物理磁盘被分成了多个分区，只靠硬件序列号确定不了往哪个分区写，\n");
                printf("         为免写错盘，程序停止。请删掉 usbBackup.ini，重新选一个独占整块磁盘的 U 盘。\n");
            } else {
                printf("\n  [错误] 没有找到硬件序列号为 %s 的盘。\n", toAnsi(g_hwSerial));
                printf("         请确认 U 盘已经插好、换上的还是同一块 U 盘；\n");
                printf("         想重新指定目标盘：删掉 usbBackup.ini 再双击本程序。\n");
            }
            rc = 2;
            goto done;
        }
    }
    printf("\n目标盘：%s  [%s]\n", toAnsi(driveRoot),
           targetIsFixed ? "本地盘/移动硬盘" : "可移动盘");

    /* ---------------- 确定盘上的备份根目录 ---------------- */
    if (g_backupDir[1] == L':') {
        /* 写的是绝对路径，必须落在目标盘上，否则会备到别处 */
        wcscpy(backupRoot, g_backupDir);
        if (_wcsnicmp(backupRoot, driveRoot, 2) != 0) {
            printf("  [错误] BackupDir 是绝对路径，但不在目标盘 %s 上：%s\n",
                   toAnsi(driveRoot), toAnsi(backupRoot));
            goto done;
        }
    } else {
        if (!pathJoin(backupRoot, driveRoot, g_backupDir)) {
            printf("  [错误] 备份目录路径过长（上限 %d 字符）\n", PATH_BUF_MAX);
            goto done;
        }
        normalizePath(backupRoot);
    }

    /* 源目录和备份目录不能互相包含，否则会自己备份自己 */
    if (isPathInside(g_sourceDir, backupRoot) || isPathInside(backupRoot, g_sourceDir)) {
        printf("  [错误] 源文件夹与备份目录相互包含，会无限递归，已中止。\n");
        printf("         源：%s\n         备：%s\n", toAnsi(g_sourceDir), toAnsi(backupRoot));
        goto done;
    }

    if (!ensureDir(backupRoot)) {
        reportError("创建备份目录失败", backupRoot);
        goto done;
    }

    printf("源文件夹：%s\n", toAnsi(g_sourceDir));
    printf("备份目录：%s\n", toAnsi(backupRoot));
    printf("硬件序列号：%s\n", toAnsi(g_hwSerial));
    {
        ULARGE_INTEGER avail;
        ULARGE_INTEGER total;

        avail.QuadPart = 0;
        total.QuadPart = 0;
        if (GetDiskFreeSpaceExW(driveRoot, &avail, &total, NULL))
            printf("可用空间：%.2f GB / 共 %.2f GB\n",
                   (double) avail.QuadPart / (1024.0 * 1024.0 * 1024.0),
                   (double) total.QuadPart / (1024.0 * 1024.0 * 1024.0));
    }

    /* ---------------- 开跑 ---------------- */
    printf("\n开始比对并备份（判据：文件大小 + 最后修改时间）...\n");
    startTick = GetTickCount64();
    scanDir(g_sourceDir, backupRoot, 0, &st);
    costTick = GetTickCount64() - startTick;

    /* ---------------- 统计结果 ---------------- */
    printf("\n--------------------- 备份结果 ---------------------\n");
    printf("  扫描文件：%lu\n", st.scanned);
    printf("  新增复制：%lu\n", st.added);
    printf("  更新覆盖：%lu\n", st.updated);
    printf("  跳过一致：%lu\n", st.skipped);
    printf("  失败    ：%lu\n", st.failed);
    printf("  耗时    ：%lu 毫秒\n", (unsigned long) costTick);
    if (g_abort || st.failed > 0)
        printf("  状态    ：已中止（遇到错误，详见上方提示）\n");
    else
        printf("  状态    ：完成\n");
    printf("---------------------------------------------------\n");

    rc = (g_abort || st.failed > 0) ? 3 : 0;

done:
    pauseBeforeExit();
    return rc;
}
