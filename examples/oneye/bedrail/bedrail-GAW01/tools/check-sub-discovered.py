#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
sub.discovered 报文校验器（host 侧）
================================================================================
用途：把「网关发现报文」的**原文**拿来在主机上做机器校验，判三条硬约束：

  ① 整串 JSON **不得含任何 < 0x20 的字节**（含 0x00）——
     云端是严格 JSON 解析器，一个控制字符就换回 `reason=envelope`
     （`Illegal unquoted character ((CTRL-CHAR, code 0))`）**整条拒绝**，
     同批里合法的条目也被一起丢掉。2026-12-01 生产事故就是这一条。
  ② `mac` 必须是**小写、冒号分隔的六段**（例 `13:57:92:46:81:01`），
     与台账 `dev_device.mac_addr` 同序（字节序的唯一事实源 = link-sdk 的
     `oneye_link_addr_str()`，见 `components/oneye-link-sdk/src/oneye_link_util.c`）。
  ③ `macLen` = **MAC 的原始字节数 6**（⛔ 不是字符串长度 17）。

两种用法
--------
  # 主机侧自测（无需硬件；含"旧缺陷会红"的反向向量）
  python tools/check-sub-discovered.py --selftest

  # 校验真实抓到的串口日志（找 `sub.discovered` 行里的 JSON 原文）
  python tools/check-sub-discovered.py serial-30s.log
  python tools/check-sub-discovered.py serial-30s.log --expect 1   # 至少要 1 条报文

退出码：0 = 全绿；1 = 有问题（打印 file:line 与首个违规字节）。
"""

import argparse
import json
import re
import sys

MAC_RE = re.compile(r"^[0-9a-f]{2}(?::[0-9a-f]{2}){5}$")
MAC_RAW_BYTES = 6


def find_problems(text):
    """返回问题列表（空 = 通过）。text = 一条发现报文的 JSON 原文。"""
    problems = []

    # ① 控制字符：逐字符判（json.loads 之前，因为解析器对它们态度不同）
    for i, ch in enumerate(text):
        if ord(ch) < 0x20:
            problems.append(
                "含 <0x20 的字节 0x%02X（下标 %d）⇒ 云端 reason=envelope 会整条拒绝"
                % (ord(ch), i)
            )
            break

    # ② 结构 + 字段形状
    try:
        doc = json.loads(text)
    except ValueError as exc:
        problems.append("不是合法 JSON：%s" % exc)
        return problems

    if not isinstance(doc, dict) or not isinstance(doc.get("items"), list):
        problems.append('形状不对：顶层必须是 {"items":[...]}')
        return problems

    items = doc["items"]
    if not items:
        problems.append("items 为空数组（⛔ 不该发空帧）")

    for idx, item in enumerate(items):
        where = "items[%d]" % idx
        if not isinstance(item, dict):
            problems.append("%s 不是对象" % where)
            continue
        for key in ("model", "productKey", "mac"):
            val = item.get(key)
            if not isinstance(val, str) or val == "":
                problems.append("%s.%s 缺失/空/非字符串" % (where, key))
        mac = item.get("mac")
        if isinstance(mac, str) and not MAC_RE.match(mac):
            problems.append(
                "%s.mac=%r 不是小写冒号六段（期望形如 13:57:92:46:81:01）" % (where, mac)
            )
        mac_len = item.get("macLen")
        if mac_len != MAC_RAW_BYTES:
            problems.append(
                "%s.macLen=%r，必须是 MAC 原始字节数 %d（⛔ 不是字符串长度 17）"
                % (where, mac_len, MAC_RAW_BYTES)
            )
        rssi = item.get("rssi")
        if not isinstance(rssi, int):
            problems.append("%s.rssi=%r 不是整数" % (where, rssi))

    return problems


def extract_json_after(line, start_marker='{"items"'):
    """从一行日志里抠出从 start_marker 开始的**配平**的 JSON 片段（尊重字符串/转义）。"""
    start = line.find(start_marker)
    if start < 0:
        return None
    depth = 0
    in_str = False
    escaped = False
    for i in range(start, len(line)):
        ch = line[i]
        if in_str:
            if escaped:
                escaped = False
            elif ch == "\\":
                escaped = True
            elif ch == '"':
                in_str = False
            continue
        if ch == '"':
            in_str = True
        elif ch == "{":
            depth += 1
        elif ch == "}":
            depth -= 1
            if depth == 0:
                return line[start:i + 1]
    return None


def run_selftest():
    """主机侧单元自测：1 条合规 + 4 条必须判红的反向向量。"""
    good = ('{"items":[{"model":"T31","productKey":"OY-THE-01",'
            '"mac":"13:57:92:46:81:01","macLen":6,"rssi":-58}]}')
    # 旧实现的形态：地址**原始字节**直接进 JSON（这里放 0x00/0x01/0x02 三个控制字符）
    ctrl = ('{"items":[{"model":"T31","productKey":"OY-THE-01",'
            '"mac":"\x00\x01\x02abc","macLen":6,"rssi":-58}]}')
    upper = ('{"items":[{"model":"T31","productKey":"OY-THE-01",'
             '"mac":"AB:CD:EF:01:23:45","macLen":6,"rssi":-58}]}')
    vec = [
        ("合规报文（小写六段 + macLen=6）", good, True),
        ("旧实现：mac 是原始字节（含 0x00）", ctrl, False),
        ("大写 MAC（必须小写）", upper, False),
        ("macLen 写成字符串长度 17", good.replace('"macLen":6', '"macLen":17'), False),
        ("JSON 被截断", good[:-2], False),
    ]
    # 补一条"小写六段但含大写十六进制"的对照：13:57:92:46:81:0A 也是大写
    failed = 0
    for name, text, want_ok in vec:
        probs = find_problems(text)
        ok = not probs
        mark = "OK  " if ok == want_ok else "FAIL"
        if ok != want_ok:
            failed += 1
        print("[%s] %-34s 期望%s / 实得%s%s" % (
            mark, name,
            "通过" if want_ok else "判红",
            "通过" if ok else "判红",
            "" if not probs else "  ← " + probs[0],
        ))
    print("\n自测：%d 条向量，%d 条不符预期" % (len(vec), failed))
    return 0 if failed == 0 else 1


def main(argv):
    ap = argparse.ArgumentParser(description="校验 sub.discovered 报文的 JSON 形状与字节合法性")
    ap.add_argument("log", nargs="?", help="串口日志文件（找 sub.discovered 行里的 JSON 原文）")
    ap.add_argument("--selftest", action="store_true", help="跑主机侧向量自测（无需硬件）")
    ap.add_argument("--expect", type=int, default=0, help="要求至少校验到 N 条报文")
    args = ap.parse_args(argv)

    if args.selftest:
        return run_selftest()
    if not args.log:
        ap.print_help()
        return 1

    checked = 0
    bad = 0
    with open(args.log, "r", encoding="utf-8", errors="replace") as fh:
        for lineno, line in enumerate(fh, 1):
            if "sub.discovered" not in line:
                continue
            body = extract_json_after(line)
            if body is None:
                continue
            checked += 1
            probs = find_problems(body)
            if probs:
                bad += 1
                for p in probs:
                    print("RED  %s:%d  %s" % (args.log, lineno, p))
                print("     原文=%r" % body)
            else:
                print("OK   %s:%d  %s" % (args.log, lineno, body))

    print("\n共校验 %d 条 sub.discovered 报文；不合规 %d 条" % (checked, bad))
    if checked < args.expect:
        print("FAIL 期望至少 %d 条，实际只找到 %d 条" % (args.expect, checked))
        return 1
    return 0 if (bad == 0 and checked > 0) else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
