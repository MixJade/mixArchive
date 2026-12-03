# coding=utf-8
# @Time    : 2026/12/3 21:11
# @Software: PyCharm

"""
深空当铺（Probably Stolen）存档模组修改脚本

用途
----
按「模组自定义名称」查找存档里的模组物品，把它的 6 个百分比标签统一改成：
    性能 = 500，效率 = 200，质量 = 500
    （BONUS_* 与 TEMP_* 各一套，共 6 个键）

如果某个模组的 _keys / _values 里缺少某些标签，脚本会自动补齐（保持两数组一致）
"""

import os
import re
import sys

# ---------------------------------------------------------------- 配置区

# 目标数值：键名 -> 要写入的 valueInt
TARGET_VALUES = {
    "BONUS_PERCENTAGE_PERFORMANCE_INT": 500,   # 性能（常驻）
    "BONUS_PERCENTAGE_EFFICIENCY_INT": 200,    # 效率（常驻）
    "BONUS_PERCENTAGE_QUALITY_INT": 500,       # 质量（常驻）
    "TEMP_PERCENTAGE_PERFORMANCE_INT": 500,    # 性能（临时）
    "TEMP_PERCENTAGE_EFFICIENCY_INT": 200,     # 效率（临时）
    "TEMP_PERCENTAGE_QUALITY_INT": 500,        # 质量（临时）
}

# 标签中文名（仅用于打印）
KEY_LABEL = {
    "BONUS_PERCENTAGE_PERFORMANCE_INT": "性能(常驻)",
    "BONUS_PERCENTAGE_EFFICIENCY_INT": "效率(常驻)",
    "BONUS_PERCENTAGE_QUALITY_INT": "质量(常驻)",
    "TEMP_PERCENTAGE_PERFORMANCE_INT": "性能(临时)",
    "TEMP_PERCENTAGE_EFFICIENCY_INT": "效率(临时)",
    "TEMP_PERCENTAGE_QUALITY_INT": "质量(临时)",
}

CUSTOM_NAME_KEY = "CUSTOM_NAME_TAG"


# ---------------------------------------------------------------- 基础工具

def read_text(path):
    with open(path, "rb") as f:
        raw = f.read()
    if raw.startswith(b"\xef\xbb\xbf"):
        return raw[3:].decode("utf-8"), True
    return raw.decode("utf-8"), False


def write_text(path, text, had_bom):
    data = text.encode("utf-8")
    if had_bom:
        data = b"\xef\xbb\xbf" + data
    tmp = path + ".tmp"
    with open(tmp, "wb") as f:
        f.write(data)
    os.replace(tmp, path)


def quote_token(depth):
    """返回该嵌套层级的「结构引号」原文形式。

    depth=0 -> "        （普通 JSON）
    depth=1 -> \"       （背包等嵌套 JSON 字符串内部）
    depth=2 -> \\\"     ...
    规律：结构引号前有 2**depth - 1 个反斜杠
    """
    return "\\" * (2 ** depth - 1) + '"'


def depth_at(text, quote_pos):
    """根据引号前的反斜杠数量判断所在嵌套层级；不是合法结构引号则返回 None"""
    k = 0
    i = quote_pos - 1
    while i >= 0 and text[i] == "\\":
        k += 1
        i -= 1
    # k = 2**d - 1
    d = 0
    while 2 ** d - 1 < k:
        d += 1
    return d if 2 ** d - 1 == k else None


def find_item_by_custom_name(text, name):
    """在原文中查找自定义名称为 name 的模组条目。

    返回若干 dict：
        {pos, depth, q, item_start, values_start, values_end, keys_start, keys_end, item_id, item_name, uuid}
    """
    results = []
    esc_name = name
    start = 0
    while True:
        pos = text.find(esc_name, start)
        if pos < 0:
            break
        start = pos + len(esc_name)

        # 名称必须是某个 internalValueString 的值：前面应为 <引号>
        qpos = pos - 1
        if qpos < 0 or text[qpos] != '"':
            continue
        depth = depth_at(text, qpos)
        if depth is None:
            continue
        q = quote_token(depth)

        # 名称所在条目必须是 CUSTOM_NAME_TAG
        entry_head = text.rfind("{" + q + "<identifier>k__BackingField" + q + ":", max(0, pos - 400), pos)
        if entry_head < 0:
            continue
        ident_m = re.match(
            re.escape("{" + q + "<identifier>k__BackingField" + q + ":" + q) + r"([^\"\\]+)",
            text[entry_head:entry_head + 200],
        )
        if not ident_m or ident_m.group(1) != CUSTOM_NAME_KEY:
            continue

        # 所属物品的 _values 数组
        values_marker = q + "_values" + q + ":["
        vmark = text.rfind(values_marker, max(0, pos - 20000), pos)
        if vmark < 0:
            continue
        values_start = vmark + len(values_marker)

        # _keys 数组
        keys_marker = q + "_keys" + q + ":["
        kmark = text.rfind(keys_marker, max(0, vmark - 20000), vmark)
        if kmark < 0:
            continue
        keys_start = kmark + len(keys_marker)
        keys_end = text.find("]", keys_start)
        if keys_end < 0 or keys_end > vmark:
            continue

        # 物品对象起点
        item_start = text.rfind("{" + q + "identifier" + q + ":", max(0, kmark - 20000), kmark)

        results.append({
            "pos": pos,
            "depth": depth,
            "q": q,
            "item_start": item_start,
            "values_start": values_start,
            "keys_start": keys_start,
            "keys_end": keys_end,
            "item_id": _field(text, item_start, q, "identifier", values_start) if item_start >= 0 else "",
            "item_name": _field(text, item_start, q, "name", values_start) if item_start >= 0 else "",
            "uuid": _field(text, item_start, q, "uuid", values_start) if item_start >= 0 else "",
            "item_types": _types(text, item_start, q, values_start) if item_start >= 0 else [],
        })
    return results


def _types(text, item_start, q, limit):
    """取物品的 itemTypes（如 ["MODULE"]）"""
    seg = text[item_start:limit]
    m = re.search(re.escape(q + "itemTypes" + q) + r":\[(.*?)]", seg)
    if not m:
        return []
    return [t for t in re.findall(re.escape(q) + r"([^\"\\]*)" + re.escape(q), m.group(1))]


def _field(text, item_start, q, field, limit):
    """取物品头部字段（identifier / name / uuid）"""
    if item_start < 0:
        return ""
    seg = text[item_start:limit]
    m = re.search(
        re.escape(q + field + q + ":")
        + r"(?:" + re.escape(q) + r'([^"\\]*)' + re.escape(q) + r"|(-?\d+))",
        seg,
    )
    if not m:
        return ""
    return m.group(1) if m.group(1) is not None else m.group(2)


def parse_entries(text, values_start, q):
    """解析 _values 数组内的条目，返回 [(start, end, key, value_int)] 与数组结束位置"""
    entries = []
    pos = values_start
    entry_pat = re.compile(
        re.escape("{" + q + "<identifier>k__BackingField" + q + ":" + q) + r"([^\"\\]+)"
    )
    bool_pat = re.compile(re.escape(q + "valueBool" + q + ":") + r"(?:true|false)}")
    int_pat = re.compile(re.escape(q + "valueInt" + q + ":") + r"(-?\d+)")

    while True:
        m = entry_pat.match(text, pos)
        if not m:
            break
        key = m.group(1)
        b = bool_pat.search(text, pos, pos + 6000)
        if not b:
            break
        end = b.end()
        iv = int_pat.search(text, pos, end)
        value = int(iv.group(1)) if iv else None
        entries.append((pos, end, key, value))
        pos = end
        if text.startswith(",", pos) and text.startswith("{", pos + 1):
            pos += 1
            continue
        break
    return entries, pos


def build_entry(q, key, value, enabled):
    """生成一条 _values 条目的原文文本"""
    return (
        "{" + q + "<identifier>k__BackingField" + q + ":" + q + key + q + ","
        + q + "<identifierName>k__BackingField" + q + ":" + q + "TYPE-STRING_" + key + q + ","
        + q + "valueEnabled" + q + ":" + ("true" if enabled else "false") + ","
        + q + "internalValueString" + q + ":" + q + q + ","
        + q + "valueInt" + q + ":" + str(value) + ","
        + q + "valueFloat" + q + ":0.0,"
        + q + "valueLong" + q + ":0,"
        + q + "valueDouble" + q + ":0.0,"
        + q + "valueBool" + q + ":false}"
    )


def process_item(text, item):
    """生成该物品的全部改写操作；返回 (edits, report)"""
    q = item["q"]
    entries, values_end = parse_entries(text, item["values_start"], q)
    existing = {e[2]: e for e in entries}

    edits = []      # (start, end, new_text)
    report = []     # 打印用
    missing = []

    int_key = q + "valueInt" + q + ":"
    for key, target in TARGET_VALUES.items():
        if key in existing:
            s, e, k, old = existing[key]
            m = re.search(re.escape(int_key) + r"(-?\d+)", text[s:e])
            if not m:
                continue
            num_start = s + m.start(1)
            num_end = s + m.end(1)
            if old != target:
                edits.append((num_start, num_end, str(target)))
            report.append((key, old, target, False))
        else:
            missing.append(key)

    # 补齐缺失标签：_keys 与 _values 同时追加（两数组必须保持一致）
    if missing:
        # 新增条目的 valueEnabled 跟随同类标签的现有取值：
        #   BONUS_* 存档里一律为 true；TEMP_* 多数是「常驻值的镜像」且为 false，
        #   置 false 可避免临时层与常驻层重复叠加。
        fam_enabled = {}
        for key, (s, e, k, old) in existing.items():
            fam = "TEMP" if key.startswith("TEMP") else ("BONUS" if key.startswith("BONUS") else None)
            if fam and fam not in fam_enabled:
                m = re.search(re.escape(q + "valueEnabled" + q + ":") + r"(true|false)", text[s:e])
                if m:
                    fam_enabled[fam] = m.group(1) == "true"
        default_enabled = {"BONUS": True, "TEMP": False}

        add_keys = ""
        add_values = ""
        for key in missing:
            fam = "TEMP" if key.startswith("TEMP") else "BONUS"
            enabled = fam_enabled.get(fam, default_enabled[fam])
            add_keys += "," + q + key + q
            add_values += "," + build_entry(q, key, TARGET_VALUES[key], enabled)
            report.append((key, None, TARGET_VALUES[key], True))
        edits.append((item["keys_end"], item["keys_end"], add_keys))
        edits.append((values_end, values_end, add_values))

    return edits, report


def apply_edits(text, all_edits):
    """all_edits: [(start, end, new)]，从后往前应用，避免偏移串位"""
    for s, e, new in sorted(all_edits, key=lambda x: (x[0], x[1]), reverse=True):
        text = text[:s] + new + text[e:]
    return text


# ---------------------------------------------------------------- 主流程

def ask(prompt):
    """读一行输入；Ctrl+C / EOF 返回 None"""
    try:
        return input(prompt).strip()
    except (EOFError, KeyboardInterrupt):
        print()
        return None


def normalize_path(raw):
    """清洗输入的存档路径：只去掉首尾空白和拖拽文件带进来的引号"""
    p = raw.strip()
    while len(p) >= 2 and p[0] in "\"'" and p[-1] == p[0]:
        p = p[1:-1].strip()
    return p


def main():
    print("=" * 52)
    print(" 深空当铺 存档模组修改")
    print("=" * 52)
    print("提示：请先退出游戏再运行，否则存档可能被游戏覆盖。")

    raw_path = ask("请输入存档路径: ")
    if raw_path is None:
        print("[取消] 未输入路径。")
        return 2
    save_path = normalize_path(raw_path)
    if not save_path:
        print("[取消] 路径为空。")
        return 2
    if not os.path.isfile(save_path):
        print("[错误] 找不到存档文件：%s" % save_path)
        return 2

    print("存档: %s" % save_path)

    name = ask("请输入要修改的模组名称: ")
    if name is None:
        print("[取消] 未输入名称。")
        return 2
    if not name:
        print("[取消] 名称为空。")
        return 2

    text, had_bom = read_text(save_path)
    items = find_item_by_custom_name(text, name)

    if not items:
        print("没有此名称的物品：%s" % name)
        return 1

    modules = [it for it in items if "MODULE" in it["item_types"]]
    if not modules:
        other = ", ".join("%s(%s)" % (it["item_name"], "/".join(it["item_types"])) for it in items)
        print("名称「%s」对应的不是模组物品：%s" % (name, other))
        print("本脚本只处理模组（itemTypes 含 MODULE）的百分比标签。")
        return 1

    print("找到 %d 处名称匹配的模组。" % len(modules))
    items = modules

    all_edits = []
    for idx, item in enumerate(items):
        print("-" * 52)
        print("[%d] 物品: %s  identifier=%s  uuid=%s"
              % (idx + 1, item["item_name"] or "?", item["item_id"] or "?", item["uuid"] or "?"))
        edits, report = process_item(text, item)
        all_edits.extend(edits)
        for key, old, new, is_new in report:
            label = KEY_LABEL.get(key, key)
            if is_new:
                print("    新增 %s（%s）= %d" % (label, key, new))
            elif old != new:
                print("    修改 %s（%s）：%s -> %d" % (label, key, old, new))
            else:
                print("    保持 %s（%s）= %d（已是目标值）" % (label, key, new))

    if not all_edits:
        print("数值已经是目标值，无需修改。")
        return 0

    new_text = apply_edits(text, all_edits)
    write_text(save_path, new_text, had_bom)

    # 校验：重新读取并检查数值
    check, _ = read_text(save_path)
    ok = True
    for item in find_item_by_custom_name(check, name):
        entries, _ = parse_entries(check, item["values_start"], item["q"])
        cur = {e[2]: e[3] for e in entries}
        for key, target in TARGET_VALUES.items():
            if cur.get(key) != target:
                ok = False
                print("[校验失败] %s = %s，期望 %d" % (key, cur.get(key), target))

    if ok:
        print("写入完成，校验通过。请启动游戏读取该存档。")
        return 0
    print("[警告] 校验未通过，需要自行还原存档")
    return 3


if __name__ == "__main__":
    sys.exit(main())
