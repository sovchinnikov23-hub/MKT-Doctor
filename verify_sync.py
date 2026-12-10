#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
Контроль соответствия версий и SHA-256 между прошивкой (src/MKT_Doctor.cpp),
C++14 стендом (cpp_harness/MKT_Doctor.cpp) и Python-симулятором (mkt_bms_sim.py).

Использование:
  python verify_sync.py
  python verify_sync.py --firmware-file path/to/MKT/src/MKT_Doctor.cpp
"""

import argparse
import hashlib
import os
import re
import sys

def sha256_file(path: str) -> str:
    with open(path, "rb") as f:
        return hashlib.sha256(f.read()).hexdigest()

def extract_cpp_meta(path: str):
    txt = open(path, "r", encoding="utf-8").read()
    ver = re.search(r'#define\s+MKT_DOCTOR_VERSION\s+"([^"]+)"', txt)
    rev = re.search(r'#define\s+MKT_DOCTOR_API_REV\s+(\d+)', txt)
    return (ver.group(1) if ver else None), (int(rev.group(1)) if rev else None)

def extract_py_meta(path: str):
    txt = open(path, "r", encoding="utf-8").read()
    ver = re.search(r'MKT_DOCTOR_VERSION\s*=\s*"([^"]+)"', txt)
    rev = re.search(r'MKT_DOCTOR_API_REV\s*=\s*(\d+)', txt)
    return (ver.group(1) if ver else None), (int(rev.group(1)) if rev else None)

def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--firmware-file", default="", help="Путь к src/MKT_Doctor.cpp в проекте ESP32")
    args = parser.parse_args()

    base = os.path.dirname(os.path.abspath(__file__))
    cpp_path = os.path.join(base, "cpp_harness", "MKT_Doctor.cpp")
    py_path  = os.path.join(base, "mkt_bms_sim.py")

    cpp_ver, cpp_rev = extract_cpp_meta(cpp_path)
    py_ver, py_rev   = extract_py_meta(py_path)
    cpp_hash = sha256_file(cpp_path)

    print(f"cpp_harness/MKT_Doctor.cpp : version={cpp_ver}, api_rev={cpp_rev}, sha256={cpp_hash}")
    print(f"mkt_bms_sim.py             : version={py_ver}, api_rev={py_rev}")

    ok = True
    if cpp_ver != py_ver or cpp_rev != py_rev:
        print("FAIL: Version/API_REV mismatch between C++ harness and Python simulator!")
        ok = False

    if args.firmware_file:
        if not os.path.exists(args.firmware_file):
            print(f"FAIL: Firmware file not found: {args.firmware_file}")
            return 1
        fw_hash = sha256_file(args.firmware_file)
        print(f"firmware src/MKT_Doctor.cpp: sha256={fw_hash}")
        if fw_hash != cpp_hash:
            print("FAIL: SHA-256 mismatch! Tests are NOT testing the exact firmware MKT_Doctor.cpp!")
            ok = False
        else:
            print("OK: Firmware and C++ harness MKT_Doctor.cpp are byte-for-byte identical.")

    if ok:
        print("SYNC CHECK PASSED!")
        return 0
    return 1

if __name__ == "__main__":
    sys.exit(main())
