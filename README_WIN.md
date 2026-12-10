# MKT BMS Simulator v1.1.0 (Windows)

Безопасный оффлайн-симулятор Makita BMS (без реальной записи во Flash).

## Что нового в v1.1.0
1. **Запрет восстановления при любом неуточнённом ненулевом коде отказа (`ниббл 40 != 0`)**: `0xF` → `HARDWARE_FAULT`, любой другой `0x1..0xE` → `UNKNOWN_OR_INSUFFICIENT` (восстановление запрещено).
2. **Проверка присутствия BMS по протоколу Makita/PocketOBI**: отсутствие Dallas 1-Wire presence pulse на `reset()` больше не обрывает диагностику, если шина отдаёт валидные ROM + 32B фрейм; наоборот, ложный pulse при пустой шине (`0xFF`/`0x00`) корректно отсекается как `ERR_NO_BATTERY`.
3. **21 тестовый сценарий** (15 базовых + 6 комбинированных и протокольных) с полным прогоном **dry-run** от исходного HEX до подготовленного блока и повторного анализа.
4. **Контроль соответствия версий (`verify_sync.py`)**: сверка `MKT_DOCTOR_VERSION`, `MKT_DOCTOR_API_REV` и SHA-256 между `src/MKT_Doctor.cpp` прошивки, C++14 стендом и Python-симулятором.

## Запуск на Windows
```bat
:: 1. Проверка синхронизации версий (укажите путь к вашему src/MKT_Doctor.cpp)
python verify_sync.py --firmware-file ..\MKT\src\MKT_Doctor.cpp

:: 2. Python GUI и автотесты (21/21)
python mkt_bms_sim.py
python mkt_bms_sim.py --test

:: 3. C++14 стенд (MinGW g++, 21/21)
g++ -std=c++14 -Wall -Wextra -Werror -Icpp_harness/shim cpp_harness/MKT_Doctor.cpp cpp_harness/test_mkt_doctor.cpp -o test_mkt_doctor.exe
test_mkt_doctor.exe
```
