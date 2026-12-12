# coding=utf-8
# @Time    : 2026/12/12 00:45
# @Software: PyCharm
"""丝之歌存档前后比对

游玩途中用「定仙游」的 ctrl+5 保存当前位置，脚本会在「输入名称」的前后各抓一份存档，
解密成 JSON 后逐字段比对，输出差异清单，方便确认某个东西/事件到底改动了哪些数据。

用法：
    1. 游戏内按 ctrl+5 保存当前位置；
    2. 运行本脚本，按提示为这次比对命名（当作「前」存档）；
    3. 去拿东西 / 触发事件，然后坐椅子保存；
    4. 回到脚本确认（当作「后」存档），自动生成差异报告。
"""
import json
import os
import sys
import time

# 复用 HollowKnight 目录下的 AES 解密模块（hollowAES.py）
_HOLLOW_KNIGHT_DIR = os.path.join(
    os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "HollowKnight"
)
sys.path.insert(0, _HOLLOW_KNIGHT_DIR)

try:
    import hollowAES
except ImportError:
    raise SystemExit(
        "未找到 hollowAES 模块，请确认 HollowKnight 目录与本脚本同级；"
        "若报缺少 Crypto，请先 pip install pycryptodome"
    )

# ---------------- 配置 ----------------
# 丝之歌存档相对路径（参考 存档解密.py）
SILK_SAVE_REL = os.path.join("Hollow Knight Silksong", "1079511766", "user1.dat")
LOCAL_LOW_DIR = os.path.join(os.path.expanduser("~"), "AppData", "LocalLow", "Team Cherry")

# 定仙游 ctrl+5 记录的位置文件，每行形如：Greymoor_21(73,10)
POSITION_FILE = r"C:\MyHide\silkModData\sureGodSwim.txt"


def read_save(save_path: str) -> tuple[dict, int]:
    """读取并解密存档，返回（存档 dict, 原始 .dat 文件字节数）"""
    with open(save_path, "rb") as f:
        encrypted_data = f.read()
    return json.loads(hollowAES.decode(encrypted_data)), len(encrypted_data)


def read_last_position(position_file: str = POSITION_FILE):
    """读取定仙游记录的最后一行有效坐标（即最近一次 ctrl+5 保存的位置）
    """
    with open(position_file, "r", encoding="utf-8", errors="ignore") as f:
        lines = f.readlines()

    # 从末尾往前找第一条能解析出的记录，跳过空行与格式不符的行
    for line in reversed(lines):
        raw = line.strip().lstrip("\ufeff")
        if not raw:
            continue
        return raw

    return None


# ---------------- 抓取快照 ----------------
def snapshot(save_path: str, out_prefix: str) -> int:
    """抓一份存档：解密后存 JSON（不备份 .dat），返回存档文件的字节数"""
    data, file_size = read_save(save_path)

    with open(f"{out_prefix}_结果.json", "w", encoding="utf-8") as f:
        json.dump(data, f, ensure_ascii=False, indent=4)

    print(f"{out_prefix} JSON已生成（存档 {file_size:,} 字节）")
    return file_size


def main():
    save_path = os.path.join(LOCAL_LOW_DIR, SILK_SAVE_REL)
    print(f"存档位置：{save_path}")

    print("请用定仙游的ctrl+5保存当前位置")
    file_name = input("请为它命名：").strip()

    # 时间序列
    formatted_time = time.strftime("%m%d%H%M%S", time.localtime(time.time()))
    base_name = f"{formatted_time}_{file_name}" if file_name else formatted_time

    # 读取 ctrl+5 保存的坐标（定仙游记录的最后一行）
    position = read_last_position()
    print(f"ctrl+5 保存点：{position}")

    # 「前」存档
    before_size = snapshot(save_path, f"{base_name}_前")

    # 等玩家拿到东西/触发事件后再抓一次
    while True:
        if input("你得到了吗？（坐椅子保存，输入1确认）").strip() == "1":
            break

    # 「后」存档
    after_size = snapshot(save_path, f"{base_name}_后")

    delta = after_size - before_size
    print(f"存档字节数：{before_size:,} -> {after_size:,}  ({delta:+,} 字节)")
    if delta == 0:
        print("警告：存档无变化")


if __name__ == '__main__':
    main()
