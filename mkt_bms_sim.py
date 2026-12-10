#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
MKT BMS Simulator v1.1.0 (Windows / Python 3 + Tkinter)
Безопасный оффлайн-симулятор Makita BMS для MKT Doctor.
- Никакой реальной записи во Flash.
- Запрет восстановления при любом неуточнённом ненулевом коде отказа (ниббл 40 != 0).
- Проверка присутствия BMS по особенностям протокола Makita/PocketOBI (непустые ROM + 32B фрейм,
  независимо от наличия Dallas 1-Wire presence pulse).
- 21 сценарий (15 базовых + 6 комбинированных и протокольных) + полная проверка dry-run.
"""

import json
import sys
import copy
from dataclasses import dataclass, field, asdict
from typing import List, Tuple, Dict

MKT_DOCTOR_VERSION = "1.1.0"
MKT_DOCTOR_API_REV = 2

LOCK_NONE         = 0x00
LOCK_CS0_MISMATCH = 0x01
LOCK_CS1_MISMATCH = 0x02
LOCK_CS2_MISMATCH = 0x04
LOCK_CHARGER_FLAG = 0x08
LOCK_CS3_MISMATCH = 0x10
LOCK_CS4_MISMATCH = 0x20

NIB_CHARGER_LOCK = 34
NIB_FAULT_CODE   = 40
NIB_CS0, NIB_CS1, NIB_CS2 = 41, 42, 43
NIB_CS3, NIB_CS4 = 62, 63
FATAL_FAULT_CODE = 0x0F

LIMITS = {
    "min_cell_v": 2.50,
    "max_cell_v": 4.25,
    "max_imbalance_v": 0.30,
    "min_temp_c": 0.0,
    "max_temp_c": 50.0,
}

def read_nibble(frame: List[int], idx: int) -> int:
    b = frame[idx >> 1]
    return ((b >> 4) & 0x0F) if (idx & 1) else (b & 0x0F)

def write_nibble(frame: List[int], idx: int, val: int) -> None:
    v = val & 0x0F
    b_idx = idx >> 1
    if idx & 1:
        frame[b_idx] = (frame[b_idx] & 0x0F) | (v << 4)
    else:
        frame[b_idx] = (frame[b_idx] & 0xF0) | v

def calc_cs(frame: List[int], start: int, end: int) -> int:
    return sum(read_nibble(frame, n) for n in range(start, end + 1)) & 0x0F

def is_buf_populated(buf: List[int]) -> bool:
    return not (all(b == 0x00 for b in buf) or all(b == 0xFF for b in buf))

def make_healthy_frame() -> List[int]:
    f = [
        0x26, 0x05, 0x10, 0x01, 0x02, 0x03, 0x04, 0x05,
        0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88,
        0x50, 0x00, 0x00, 0x00, 0x00, 0x00, 0x12, 0x34,
        0x00, 0x00, 0x15, 0x00, 0x00, 0x00, 0x00, 0x00,
    ]
    write_nibble(f, NIB_CHARGER_LOCK, 0)
    write_nibble(f, NIB_FAULT_CODE, 0)
    write_nibble(f, NIB_CS0, calc_cs(f, 0, 15))
    write_nibble(f, NIB_CS1, calc_cs(f, 16, 31))
    write_nibble(f, NIB_CS2, calc_cs(f, 32, 40))
    write_nibble(f, NIB_CS3, calc_cs(f, 44, 47))
    write_nibble(f, NIB_CS4, calc_cs(f, 48, 61))
    return f

@dataclass
class BmsProfile:
    name: str = "01. Исправная BMS"
    description: str = "Нормальные напряжения, температура и все контрольные суммы."
    expected_verdict: str = "UNKNOWN_OR_INSUFFICIENT"
    reset_pulse: bool = True
    controller_type: str = "STANDARD"
    model: str = "BL1850B"
    rom_id: List[int] = field(default_factory=lambda: [0x28, 0xAA, 0xBB, 0xCC, 0x01, 0x02, 0x03, 0x99])
    frame: List[int] = field(default_factory=make_healthy_frame)
    cells: List[float] = field(default_factory=lambda: [3.85, 3.85, 3.85, 3.85, 3.85])
    temp1: float = 24.5
    temp2: float = 24.0

def analyze_frame(frame: List[int]) -> Dict:
    valid = is_buf_populated(frame)
    if not valid:
        return {"bus_valid": False, "primary_mask": 0, "secondary_mask": 0,
                "charger_lock": 0, "fault_code": 0, "stored_cs": [0]*5, "computed_cs": [0]*5}
    ch_lock = read_nibble(frame, NIB_CHARGER_LOCK)
    fault = read_nibble(frame, NIB_FAULT_CODE)
    stored = [read_nibble(frame, n) for n in (NIB_CS0, NIB_CS1, NIB_CS2, NIB_CS3, NIB_CS4)]
    computed = [
        calc_cs(frame, 0, 15),
        calc_cs(frame, 16, 31),
        calc_cs(frame, 32, 40),
        calc_cs(frame, 44, 47),
        calc_cs(frame, 48, 61),
    ]
    p_mask = 0
    s_mask = 0
    if stored[0] != computed[0]: p_mask |= LOCK_CS0_MISMATCH
    if stored[1] != computed[1]: p_mask |= LOCK_CS1_MISMATCH
    if stored[2] != computed[2]: p_mask |= LOCK_CS2_MISMATCH
    if ch_lock != 0:             p_mask |= LOCK_CHARGER_FLAG
    if stored[3] != computed[3]: s_mask |= LOCK_CS3_MISMATCH
    if stored[4] != computed[4]: s_mask |= LOCK_CS4_MISMATCH
    return {
        "bus_valid": True, "primary_mask": p_mask, "secondary_mask": s_mask,
        "charger_lock": ch_lock, "fault_code": fault,
        "stored_cs": stored, "computed_cs": computed,
    }

def build_candidate(original: List[int]) -> List[int]:
    cand = list(original)
    write_nibble(cand, NIB_CHARGER_LOCK, 0)
    write_nibble(cand, NIB_CS0, calc_cs(cand, 0, 15))
    write_nibble(cand, NIB_CS1, calc_cs(cand, 16, 31))
    write_nibble(cand, NIB_CS2, calc_cs(cand, 32, 40))
    return cand

def validate_candidate(original: List[int], candidate: List[int]) -> bool:
    for i in range(32):
        if i in (17, 20, 21):
            continue
        if original[i] != candidate[i]:
            return False
    if read_nibble(original, 35) != read_nibble(candidate, 35):
        return False
    if read_nibble(original, NIB_FAULT_CODE) != read_nibble(candidate, NIB_FAULT_CODE):
        return False
    chk = analyze_frame(candidate)
    return chk["bus_valid"] and chk["primary_mask"] == LOCK_NONE and chk["charger_lock"] == 0

def evaluate_profile(p: BmsProfile) -> Tuple[str, str, bool]:
    """Зеркалит MKT_Doctor.cpp v1.1.0 (API rev 2)."""
    # Проверка присутствия по Makita/PocketOBI: непустые ROM и 32-байтовый фрейм
    if not (is_buf_populated(p.rom_id) and is_buf_populated(p.frame)):
        return "UNKNOWN_OR_INSUFFICIENT", "No valid BMS response (empty ROM/32-byte frame: all 0x00 or 0xFF).", False

    an = analyze_frame(p.frame)
    if p.controller_type != "STANDARD":
        return "UNKNOWN_OR_INSUFFICIENT", f"Unsupported controller ({p.controller_type}).", False

    if an["fault_code"] == FATAL_FAULT_CODE:
        return "HARDWARE_FAULT", "Fatal BMS fault code (0xF) present in nibble 40.", False

    if an["fault_code"] != 0:
        return "UNKNOWN_OR_INSUFFICIENT", f"Unspecified non-zero BMS fault code (0x{an['fault_code']:X}) in nibble 40. Recovery forbidden.", False

    valid_cells = [v for v in p.cells if v > 0.01]
    for i, v in enumerate(p.cells):
        if v <= 0.01:
            continue
        if v < LIMITS["min_cell_v"]:
            return "HARDWARE_FAULT", f"Cell {i+1} critically low ({v:.3f}V < {LIMITS['min_cell_v']:.2f}V).", False
        if v > LIMITS["max_cell_v"]:
            return "HARDWARE_FAULT", f"Cell {i+1} overvoltage ({v:.3f}V > {LIMITS['max_cell_v']:.2f}V).", False

    if len(valid_cells) < 5:
        return "UNKNOWN_OR_INSUFFICIENT", "Insufficient cell telemetry (expected 5 valid cell voltages).", False

    imbalance = max(valid_cells) - min(valid_cells)
    if imbalance > LIMITS["max_imbalance_v"]:
        return "HARDWARE_FAULT", f"Severe cell imbalance ({imbalance:.3f}V > {LIMITS['max_imbalance_v']:.2f}V).", False

    if not (LIMITS["min_temp_c"] <= p.temp1 <= LIMITS["max_temp_c"]):
        return "HARDWARE_FAULT", f"Temp1 out of safe range ({p.temp1:.1f}C).", False
    if p.temp2 > 0.1 and not (LIMITS["min_temp_c"] <= p.temp2 <= LIMITS["max_temp_c"]):
        return "HARDWARE_FAULT", f"Temp2 out of safe range ({p.temp2:.1f}C).", False

    if an["secondary_mask"] != LOCK_NONE:
        return "UNKNOWN_OR_INSUFFICIENT", "Secondary checksum mismatch (CS3/CS4 in byte 31).", False

    if an["primary_mask"] == LOCK_NONE:
        return "UNKNOWN_OR_INSUFFICIENT", "Battery frame is healthy and unlocked. No repair needed.", False

    return "SOFTWARE_LOCK", "Software lock confirmed with healthy cells and temperature.", True

def build_21_scenarios() -> List[BmsProfile]:
    scenarios = []
    scenarios.append(BmsProfile("01. Исправная BMS", "Все ячейки 3.85 В, 24.5 C, КС верны.", "UNKNOWN_OR_INSUFFICIENT"))

    p2 = BmsProfile("02. Флаг блокировки ЗУ (N34=1)", "Установлен ниббл 34 = 1.", "SOFTWARE_LOCK")
    write_nibble(p2.frame, NIB_CHARGER_LOCK, 1)
    scenarios.append(p2)

    for label, nib in [("03. Нарушена CS0", NIB_CS0), ("04. Нарушена CS1", NIB_CS1), ("05. Нарушена CS2", NIB_CS2)]:
        p = BmsProfile(label, f"Искажена {label[-3:]}.", "SOFTWARE_LOCK")
        write_nibble(p.frame, nib, (read_nibble(p.frame, nib) + 1) & 0x0F)
        scenarios.append(p)

    for label, nib in [("06. Нарушена CS3", NIB_CS3), ("07. Нарушена CS4", NIB_CS4)]:
        p = BmsProfile(label, f"Искажена вторичная {label[-3:]}.", "UNKNOWN_OR_INSUFFICIENT")
        write_nibble(p.frame, nib, (read_nibble(p.frame, nib) + 1) & 0x0F)
        scenarios.append(p)

    p8 = BmsProfile("08. Критический код отказа 0xF", "Ниббл 40 = 0xF.", "HARDWARE_FAULT")
    write_nibble(p8.frame, NIB_CHARGER_LOCK, 1); write_nibble(p8.frame, NIB_FAULT_CODE, 0x0F)
    scenarios.append(p8)

    p9 = BmsProfile("09. Пониженное напряжение ячейки", "C3 = 2.15 В.", "HARDWARE_FAULT", cells=[3.85, 3.85, 2.15, 3.85, 3.85])
    write_nibble(p9.frame, NIB_CHARGER_LOCK, 1); scenarios.append(p9)

    p10 = BmsProfile("10. Повышенное напряжение ячейки", "C1 = 4.35 В.", "HARDWARE_FAULT", cells=[4.35, 3.85, 3.85, 3.85, 3.85])
    write_nibble(p10.frame, NIB_CHARGER_LOCK, 1); scenarios.append(p10)

    p11 = BmsProfile("11. Сильный разбаланс ячеек", "Δ = 0.50 В.", "HARDWARE_FAULT", cells=[3.45, 3.95, 3.80, 3.80, 3.80])
    write_nibble(p11.frame, NIB_CHARGER_LOCK, 1); scenarios.append(p11)

    p12 = BmsProfile("12. Повышенная температура", "Temp1 = 58.0 C.", "HARDWARE_FAULT", temp1=58.0)
    write_nibble(p12.frame, NIB_CHARGER_LOCK, 1); scenarios.append(p12)

    p13 = BmsProfile("13. Недостаточно данных датчиков", "C5 = 0.00 В.", "UNKNOWN_OR_INSUFFICIENT", cells=[3.85, 3.85, 3.85, 3.85, 0.00])
    write_nibble(p13.frame, NIB_CHARGER_LOCK, 1); scenarios.append(p13)

    p14 = BmsProfile("14. Нет ответа BMS (0xFF)", "Шина пуста.", "UNKNOWN_OR_INSUFFICIENT",
                     reset_pulse=False, rom_id=[0xFF]*8, frame=[0xFF]*32)
    scenarios.append(p14)

    p15 = BmsProfile("15. Неподдерживаемый контроллер (F0513)", "Контроллер F0513.", "UNKNOWN_OR_INSUFFICIENT",
                     controller_type="F0513", model="BL1830")
    write_nibble(p15.frame, NIB_CHARGER_LOCK, 1); scenarios.append(p15)

    # Комбинированные и протокольные сценарии
    p16 = BmsProfile("16. COMBO: N34=1 + Fault 0x5", "Неуточнённый ненулевой код отказа 0x5 — запрет!", "UNKNOWN_OR_INSUFFICIENT")
    write_nibble(p16.frame, NIB_CHARGER_LOCK, 1); write_nibble(p16.frame, NIB_FAULT_CODE, 0x05)
    scenarios.append(p16)

    p17 = BmsProfile("17. COMBO: N34=1 + CS0+CS1+CS2", "Множественная программная блокировка (Dry-Run).", "SOFTWARE_LOCK")
    write_nibble(p17.frame, NIB_CHARGER_LOCK, 1)
    for nib, d in ((NIB_CS0, 1), (NIB_CS1, 2), (NIB_CS2, 3)):
        write_nibble(p17.frame, nib, (read_nibble(p17.frame, nib) + d) & 0x0F)
    scenarios.append(p17)

    p18 = BmsProfile("18. COMBO: N34=1 + Temp2=55C", "Перегрев второго датчика при нормальном Temp1.", "HARDWARE_FAULT", temp1=25.0, temp2=55.0)
    write_nibble(p18.frame, NIB_CHARGER_LOCK, 1); scenarios.append(p18)

    p19 = BmsProfile("19. COMBO: LowCell + Imbalance + CS3", "Аппаратная неисправность + битая CS3.", "HARDWARE_FAULT",
                     cells=[3.85, 2.30, 3.85, 3.85, 4.10])
    write_nibble(p19.frame, NIB_CHARGER_LOCK, 1)
    write_nibble(p19.frame, NIB_CS3, (read_nibble(p19.frame, NIB_CS3) + 1) & 0x0F)
    scenarios.append(p19)

    p20 = BmsProfile("20. MAKITA: No Reset Pulse + Valid Frame", "Нет Dallas pulse, но фрейм валиден (N34=1).", "SOFTWARE_LOCK", reset_pulse=False)
    write_nibble(p20.frame, NIB_CHARGER_LOCK, 1); scenarios.append(p20)

    p21 = BmsProfile("21. MAKITA: False Reset Pulse + 0xFF Bus", "Ложный pulse, но ROM и фрейм = 0xFF.", "UNKNOWN_OR_INSUFFICIENT",
                     reset_pulse=True, rom_id=[0xFF]*8, frame=[0xFF]*32)
    scenarios.append(p21)

    return scenarios

def run_cli_tests() -> int:
    print(f"=== MKT Python Simulator (Version {MKT_DOCTOR_VERSION}, API rev {MKT_DOCTOR_API_REV}) ===")
    scenarios = build_21_scenarios()
    passed = 0
    for sc in scenarios:
        verdict, reason, allowed = evaluate_profile(sc)
        ok = (verdict == sc.expected_verdict) and not (verdict != "SOFTWARE_LOCK" and allowed)
        if ok and allowed:
            cand = build_candidate(sc.frame)
            rechk = analyze_frame(cand)
            ok = validate_candidate(sc.frame, cand) and rechk["primary_mask"] == 0 and rechk["charger_lock"] == 0 and rechk["secondary_mask"] == 0
        passed += int(ok)
        print(f"{sc.name:<42} | EXP: {sc.expected_verdict:<23} | ACT: {verdict:<23} | {'PASS' if ok else 'FAIL'} | {reason}")
    print(f"\nPYTHON SIMULATOR SUMMARY: {passed}/{len(scenarios)} PASSED")
    return 0 if passed == len(scenarios) else 1

def launch_gui():
    import tkinter as tk
    from tkinter import ttk, filedialog

    root = tk.Tk()
    root.title(f"MKT BMS Simulator v{MKT_DOCTOR_VERSION} — Safe Dry-Run Only (No Flash Write)")
    root.geometry("940x680")

    scenarios = build_21_scenarios()
    current = copy.deepcopy(scenarios[0])

    top = ttk.Frame(root, padding=8); top.pack(fill="x")
    ttk.Label(top, text="Сценарий:").pack(side="left")
    sc_var = tk.StringVar(value=scenarios[0].name)
    sc_combo = ttk.Combobox(top, textvariable=sc_var, values=[s.name for s in scenarios], width=44, state="readonly")
    sc_combo.pack(side="left", padx=6)

    ctrl_var = tk.StringVar(value=current.controller_type)
    ttk.Label(top, text="Контроллер:").pack(side="left", padx=(8, 2))
    ttk.Combobox(top, textvariable=ctrl_var, values=["STANDARD", "F0513", "UNKNOWN"], width=10, state="readonly").pack(side="left")

    mid = ttk.Frame(root, padding=8); mid.pack(fill="both", expand=True)
    left = ttk.LabelFrame(mid, text="Параметры виртуальной BMS", padding=8)
    left.pack(side="left", fill="both", expand=True, padx=(0, 6))

    cell_vars = [tk.DoubleVar(value=v) for v in current.cells]
    cells_row = ttk.Frame(left); cells_row.pack(fill="x", pady=4)
    for i in range(5):
        ttk.Label(cells_row, text=f"C{i+1}:").pack(side="left")
        ttk.Entry(cells_row, textvariable=cell_vars[i], width=6).pack(side="left", padx=(2, 8))

    temp_row = ttk.Frame(left); temp_row.pack(fill="x", pady=4)
    t1_var = tk.DoubleVar(value=current.temp1); t2_var = tk.DoubleVar(value=current.temp2)
    ttk.Label(temp_row, text="Temp1 (°C):").pack(side="left"); ttk.Entry(temp_row, textvariable=t1_var, width=7).pack(side="left", padx=(2, 12))
    ttk.Label(temp_row, text="Temp2 (°C):").pack(side="left"); ttk.Entry(temp_row, textvariable=t2_var, width=7).pack(side="left", padx=2)

    hex_text = tk.Text(left, height=4, width=52, font=("Consolas", 10))
    hex_text.pack(fill="x", pady=6)

    right = ttk.LabelFrame(mid, text="Журнал диагностики и Dry-Run", padding=8)
    right.pack(side="right", fill="both", expand=True)
    log_box = tk.Text(right, font=("Consolas", 9)); log_box.pack(fill="both", expand=True)

    def log(msg: str):
        log_box.insert("end", msg + "\n"); log_box.see("end")

    def refresh():
        hex_text.delete("1.0", "end")
        hex_text.insert("1.0", "ROM  : " + " ".join(f"{b:02X}" for b in current.rom_id) + "\n"
                        + "00-15: " + " ".join(f"{b:02X}" for b in current.frame[:16]) + "\n"
                        + "16-31: " + " ".join(f"{b:02X}" for b in current.frame[16:]))

    def on_select(_evt=None):
        nonlocal current
        current = copy.deepcopy(scenarios[sc_combo.current()])
        ctrl_var.set(current.controller_type)
        for i in range(5): cell_vars[i].set(current.cells[i])
        t1_var.set(current.temp1); t2_var.set(current.temp2)
        refresh(); log(f"--- Загружен: {current.name} ---")

    sc_combo.bind("<<ComboboxSelected>>", on_select)

    def run_dry_run():
        current.controller_type = ctrl_var.get()
        current.cells = [v.get() for v in cell_vars]
        current.temp1 = t1_var.get(); current.temp2 = t2_var.get()
        v, r, allowed = evaluate_profile(current)
        log(f"[ДИАГНОСТИКА] {v} | Разрешено: {'ДА (DRY-RUN)' if allowed else 'НЕТ'} | {r}")
        if allowed:
            cand = build_candidate(current.frame)
            ok = validate_candidate(current.frame, cand)
            re = analyze_frame(cand)
            log("  ORIG: " + " ".join(f"{b:02X}" for b in current.frame))
            log("  CAND: " + " ".join(f"{b:02X}" for b in cand))
            log(f"  RE-CHECK: valid={ok}, primaryMask=0x{re['primary_mask']:02X}, N34={re['charger_lock']}, flashWrite=BLOCKED")

    def run_all():
        log("=== 21 АВТОТЕСТ ===")
        passed = 0
        for sc in build_21_scenarios():
            v, r, allowed = evaluate_profile(sc)
            ok = (v == sc.expected_verdict) and not (v != "SOFTWARE_LOCK" and allowed)
            if ok and allowed:
                cand = build_candidate(sc.frame)
                ok = validate_candidate(sc.frame, cand)
            passed += int(ok)
            log(f"[{'PASS' if ok else 'FAIL'}] {sc.name}: {v}")
        log(f"=== ИТОГ: {passed}/21 PASSED ===\n")

    bar = ttk.Frame(root, padding=8); bar.pack(fill="x")
    ttk.Button(bar, text="Запустить Dry-Run", command=run_dry_run).pack(side="left", padx=4)
    ttk.Button(bar, text="Прогнать 21 тест", command=run_all).pack(side="left", padx=4)
    refresh(); root.mainloop()

if __name__ == "__main__":
    if "--test" in sys.argv:
        sys.exit(run_cli_tests())
    launch_gui()
