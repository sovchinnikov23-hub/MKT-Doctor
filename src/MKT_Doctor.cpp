// src/MKT_Doctor.cpp
// Самостоятельный модуль диагностики и безопасного восстановления Makita BMS для проекта MKT.
// Платформа: ESP32-C3 (PlatformIO / Arduino framework).
//
// ВАЖНО ПО БЕЗОПАСНОСТИ:
// По умолчанию запись во флеш BMS ЗАБЛОКИРОВАНА (MKT_DOCTOR_ALLOW_FLASH_WRITE = 0).
// Перед включением записи на реальном аккумуляторе необходимо сверить неподтверждённые
// параметры протокола (см. комментарии UNVERIFIED ниже) с файлом protocol.cpp:
//   1. Точный формат, длина ответа и управление питанием для команды ARM (CC F0 00).
//   2. Точные задержки цикла питания (busPowerCycle) после команды сохранения (55 A5).
//   3. Межбайтовые тайминги при передаче 34-байтового пакета записи по OneWire.

#include "MakitaBMS.h"
#include <string.h>
#include <stdio.h>

// ============================================================================
// Конфигурация безопасности записи
// ============================================================================
// 0 = безопасный режим (диагностика + подготовка и проверка блока БЕЗ записи в BMS)
// 1 = разрешить реальную запись во флеш BMS (только после верификации таймингов!)
#ifndef MKT_DOCTOR_ALLOW_FLASH_WRITE
#define MKT_DOCTOR_ALLOW_FLASH_WRITE 0
#endif

// Полярность управления питанием BMS в схеме MKT (через NPN-транзистор):
// LOW = питание ВКЛ, HIGH = питание ВЫКЛ (подтверждено по MakitaBMS.cpp).
static constexpr uint8_t MKT_PWR_ON  = LOW;
static constexpr uint8_t MKT_PWR_OFF = HIGH;

// ============================================================================
// Константы структуры 32-байтового блока Makita BMS
// (в response[40] из MakitaBMS::readStaticData это байты [8..39])
// ============================================================================
namespace MktFrameSpec {
    static constexpr size_t ROM_SIZE   = 8;
    static constexpr size_t FRAME_SIZE = 32;
    static constexpr size_t FULL_SIZE  = ROM_SIZE + FRAME_SIZE;

    // Индексы 4-битных нибблов (чётный = младшие 4 бита байта, нечётный = старшие 4 бита)
    static constexpr uint8_t NIB_CHARGER_LOCK = 34; // байт 17, low nibble (0 = разблокировано для ЗУ)
    static constexpr uint8_t NIB_FAULT_CODE   = 40; // байт 20, low nibble (код отказа, НЕ ИЗМЕНЯТЬ!)
    static constexpr uint8_t NIB_CS0          = 41; // байт 20, high nibble = sum(0..15)  & 0x0F
    static constexpr uint8_t NIB_CS1          = 42; // байт 21, low nibble  = sum(16..31) & 0x0F
    static constexpr uint8_t NIB_CS2          = 43; // байт 21, high nibble = sum(32..40) & 0x0F
    static constexpr uint8_t NIB_CS3          = 62; // байт 31, low nibble  = sum(44..47) & 0x0F
    static constexpr uint8_t NIB_CS4          = 63; // байт 31, high nibble = sum(48..61) & 0x0F

    static constexpr uint8_t FATAL_FAULT_CODE = 0x0F; // Критический/невосстановимый отказ

    // Диапазоны расчёта контрольных сумм (включительно)
    static constexpr uint8_t CS0_START = 0,  CS0_END = 15;
    static constexpr uint8_t CS1_START = 16, CS1_END = 31;
    static constexpr uint8_t CS2_START = 32, CS2_END = 40;
    static constexpr uint8_t CS3_START = 44, CS3_END = 47;
    static constexpr uint8_t CS4_START = 48, CS4_END = 61;

    // Команды протокола (подтверждённые и требующие дополнительной сверки)
    static const uint8_t CMD_READ_FRAME[2]  = { 0xAA, 0x00 }; // Подтверждено (MakitaBMS.cpp)
    static const uint8_t CMD_ARM_WRITE[2]   = { 0xF0, 0x00 }; // UNVERIFIED: сверить длину/ответ с protocol.cpp
    static const uint8_t CMD_WRITE_OP[2]    = { 0x0F, 0x00 }; // Код записи 32 байт через 0x33
    static const uint8_t CMD_COMMIT_OP[2]   = { 0x55, 0xA5 }; // Код фиксации записи через 0x33

    // Тайминги (UNVERIFIED для операции записи — сверить с protocol.cpp)
    static constexpr uint32_t DELAY_POWER_STABILIZE_MS = 400;  // Подтверждено (MakitaBMS.cpp)
    static constexpr uint32_t DELAY_STEP_MS            = 30;   // Из unlock.cpp между этапами записи
    static constexpr uint32_t DELAY_COMMIT_OFF_MS      = 500;  // UNVERIFIED: точное время busPowerCycle() неизвестно
    static constexpr uint32_t DELAY_POST_WRITE_US      = 400;  // Из ow33()
}

// ============================================================================
// Типы данных, флаги и структуры результата MKT Doctor
// ============================================================================
#ifndef MKT_DOCTOR_TYPES_DEFINED
#define MKT_DOCTOR_TYPES_DEFINED
enum DoctorLockBits : uint8_t {
    LOCK_NONE          = 0x00,
    LOCK_CS0_MISMATCH  = 0x01, // Нарушена CS0 (нибблы 0..15)
    LOCK_CS1_MISMATCH  = 0x02, // Нарушена CS1 (нибблы 16..31) — внутренняя блокировка BMS
    LOCK_CS2_MISMATCH  = 0x04, // Нарушена CS2 (нибблы 32..40)
    LOCK_CHARGER_FLAG  = 0x08, // Установлен ниббл 34 (блокировка зарядного устройства)
    LOCK_CS3_MISMATCH  = 0x10, // Нарушена вторичная CS3 (нибблы 44..47) — информативно/целостность
    LOCK_CS4_MISMATCH  = 0x20  // Нарушена вторичная CS4 (нибблы 48..61) — информативно/целостность
};

enum class DoctorVerdict : uint8_t {
    UNKNOWN_OR_INSUFFICIENT = 0, // Недостаточно данных / неподдерживаемая BMS / нет блокировки
    SOFTWARE_LOCK           = 1, // Программная блокировка, железо в норме — восстановление допустимо
    HARDWARE_FAULT          = 2  // Аппаратная неисправность — запись КАТЕГОРИЧЕСКИ запрещена
};

enum class DoctorRepairStatus : uint8_t {
    NOT_RUN = 0,
    DRY_RUN_READY,          // Безопасный режим: блок подготовлен и проверен, запись отключена
    DENIED_BY_SAFETY,       // Отказано проверкой безопасности
    ERR_NO_BATTERY,         // Аккумулятор не отвечает
    ERR_PATCH_VALIDATION,   // Внутренняя ошибка валидации изменённого блока
    ERR_REREAD_FAILED,      // Не удалось повторно считать 32-байтовый блок после записи
    ERR_STILL_LOCKED,       // Запись выполнена, но повторное чтение показало сохранение блокировки
    VERIFIED_UNLOCKED       // УСПЕХ: повторное чтение подтвердило снятие блокировки и верные КС
};

// Пороги безопасности для стандартных Li-Ion 5S сборок Makita (18V LXT).
// Все значения вынесены в структуру для прозрачности и возможной настройки под конкретную химию.
struct DoctorSafetyLimits {
    float minCellVoltageV   = 2.50f; // Нижний безопасный порог для Li-Ion ячейки
    float maxCellVoltageV   = 4.25f; // Верхний безопасный порог
    float maxCellImbalanceV = 0.30f; // Максимально допустимый разбаланс между ячейками
    float minTempC          = 0.0f;  // Минимальная рабочая температура при обслуживании
    float maxTempC          = 50.0f; // Максимальная безопасная температура
};

struct DoctorFrameAnalysis {
    bool    busValid          = false; // Фрейм не пустой (не все 0x00 и не все 0xFF)
    uint8_t chargerLockNibble = 0;     // Ниббл 34
    uint8_t faultCodeNibble   = 0;     // Ниббл 40
    uint8_t primaryLockMask   = 0;     // Биты LOCK_CS0..LOCK_CHARGER_FLAG
    uint8_t secondaryCsMask   = 0;     // Биты LOCK_CS3..LOCK_CS4
    uint8_t storedCs[5]       = {0};   // CS0..CS4, считанные из фрейма
    uint8_t computedCs[5]     = {0};   // CS0..CS4, вычисленные по формуле
};

struct DoctorReport {
    DoctorVerdict      verdict      = DoctorVerdict::UNKNOWN_OR_INSUFFICIENT;
    DoctorRepairStatus repairStatus = DoctorRepairStatus::NOT_RUN;

    uint8_t romId[MktFrameSpec::ROM_SIZE]            = {0};
    uint8_t originalFrame[MktFrameSpec::FRAME_SIZE]  = {0};
    uint8_t candidateFrame[MktFrameSpec::FRAME_SIZE] = {0};
    uint8_t verifiedFrame[MktFrameSpec::FRAME_SIZE]  = {0};

    bool hasOriginalFrame  = false;
    bool hasCandidateFrame = false;
    bool hasVerifiedFrame  = false;

    DoctorFrameAnalysis beforeAnalysis;
    DoctorFrameAnalysis afterAnalysis;

    String controllerType;
    String model;
    String reason;
    String details;
};
#endif // MKT_DOCTOR_TYPES_DEFINED

// ============================================================================
// Вспомогательные чистые функции работы с 32-байтовым блоком (без зависимости от железа)
// ============================================================================
namespace MktDoctorCodec {

    uint8_t readNibble(const uint8_t frame[MktFrameSpec::FRAME_SIZE], uint8_t nibbleIdx) {
        const uint8_t byteVal = frame[nibbleIdx >> 1];
        return (nibbleIdx & 0x01) ? static_cast<uint8_t>((byteVal >> 4) & 0x0F)
                                  : static_cast<uint8_t>(byteVal & 0x0F);
    }

    void writeNibble(uint8_t frame[MktFrameSpec::FRAME_SIZE], uint8_t nibbleIdx, uint8_t value) {
        const uint8_t masked = value & 0x0F;
        uint8_t &target = frame[nibbleIdx >> 1];
        if (nibbleIdx & 0x01) {
            target = static_cast<uint8_t>((target & 0x0F) | (masked << 4));
        } else {
            target = static_cast<uint8_t>((target & 0xF0) | masked);
        }
    }

    uint8_t computeRangeChecksum(const uint8_t frame[MktFrameSpec::FRAME_SIZE],
                                 uint8_t firstNibble,
                                 uint8_t lastNibble) {
        uint16_t acc = 0;
        for (uint8_t n = firstNibble; n <= lastNibble; ++n) {
            acc += readNibble(frame, n);
        }
        return static_cast<uint8_t>(acc & 0x0F);
    }

    bool isFramePopulated(const uint8_t frame[MktFrameSpec::FRAME_SIZE]) {
        bool allZero = true;
        bool allFF   = true;
        for (size_t i = 0; i < MktFrameSpec::FRAME_SIZE; ++i) {
            if (frame[i] != 0x00) allZero = false;
            if (frame[i] != 0xFF) allFF   = false;
        }
        return !(allZero || allFF);
    }

    DoctorFrameAnalysis analyzeFrame(const uint8_t frame[MktFrameSpec::FRAME_SIZE]) {
        DoctorFrameAnalysis res;
        res.busValid = isFramePopulated(frame);
        if (!res.busValid) {
            return res;
        }

        res.chargerLockNibble = readNibble(frame, MktFrameSpec::NIB_CHARGER_LOCK);
        res.faultCodeNibble   = readNibble(frame, MktFrameSpec::NIB_FAULT_CODE);

        res.storedCs[0] = readNibble(frame, MktFrameSpec::NIB_CS0);
        res.storedCs[1] = readNibble(frame, MktFrameSpec::NIB_CS1);
        res.storedCs[2] = readNibble(frame, MktFrameSpec::NIB_CS2);
        res.storedCs[3] = readNibble(frame, MktFrameSpec::NIB_CS3);
        res.storedCs[4] = readNibble(frame, MktFrameSpec::NIB_CS4);

        res.computedCs[0] = computeRangeChecksum(frame, MktFrameSpec::CS0_START, MktFrameSpec::CS0_END);
        res.computedCs[1] = computeRangeChecksum(frame, MktFrameSpec::CS1_START, MktFrameSpec::CS1_END);
        res.computedCs[2] = computeRangeChecksum(frame, MktFrameSpec::CS2_START, MktFrameSpec::CS2_END);
        res.computedCs[3] = computeRangeChecksum(frame, MktFrameSpec::CS3_START, MktFrameSpec::CS3_END);
        res.computedCs[4] = computeRangeChecksum(frame, MktFrameSpec::CS4_START, MktFrameSpec::CS4_END);

        if (res.storedCs[0] != res.computedCs[0]) res.primaryLockMask   |= LOCK_CS0_MISMATCH;
        if (res.storedCs[1] != res.computedCs[1]) res.primaryLockMask   |= LOCK_CS1_MISMATCH;
        if (res.storedCs[2] != res.computedCs[2]) res.primaryLockMask   |= LOCK_CS2_MISMATCH;
        if (res.chargerLockNibble != 0)           res.primaryLockMask   |= LOCK_CHARGER_FLAG;
        if (res.storedCs[3] != res.computedCs[3]) res.secondaryCsMask   |= LOCK_CS3_MISMATCH;
        if (res.storedCs[4] != res.computedCs[4]) res.secondaryCsMask   |= LOCK_CS4_MISMATCH;

        return res;
    }

    // Формирует исправленный 32-байтовый блок:
    // сбрасывает ТОЛЬКО ниббл 34 и пересчитывает CS0, CS1, CS2.
    // Ниббл 40 (код отказа) и все остальные байты (включая диапазон CS3/CS4) не трогаются.
    void buildCandidateFrame(const uint8_t original[MktFrameSpec::FRAME_SIZE],
                             uint8_t candidate[MktFrameSpec::FRAME_SIZE]) {
        memcpy(candidate, original, MktFrameSpec::FRAME_SIZE);

        // 1. Сбрасываем флаг блокировки ЗУ (ниббл 34)
        writeNibble(candidate, MktFrameSpec::NIB_CHARGER_LOCK, 0x00);

        // 2. Пересчитываем основные КС (CS2 обязательно ПОСЛЕ сброса ниббла 34)
        writeNibble(candidate, MktFrameSpec::NIB_CS0,
                    computeRangeChecksum(candidate, MktFrameSpec::CS0_START, MktFrameSpec::CS0_END));
        writeNibble(candidate, MktFrameSpec::NIB_CS1,
                    computeRangeChecksum(candidate, MktFrameSpec::CS1_START, MktFrameSpec::CS1_END));
        writeNibble(candidate, MktFrameSpec::NIB_CS2,
                    computeRangeChecksum(candidate, MktFrameSpec::CS2_START, MktFrameSpec::CS2_END));
    }

    // Строгая верификация подготовленного блока перед записью
    bool validateCandidateFrame(const uint8_t original[MktFrameSpec::FRAME_SIZE],
                                const uint8_t candidate[MktFrameSpec::FRAME_SIZE]) {
        // 1. Разрешено менять только байты 17 (ниббл 34), 20 (CS0) и 21 (CS1/CS2)
        for (size_t i = 0; i < MktFrameSpec::FRAME_SIZE; ++i) {
            if (i == 17 || i == 20 || i == 21) continue;
            if (original[i] != candidate[i]) {
                return false;
            }
        }

        // 2. Старший ниббл байта 17 (ниббл 35) обязан остаться неизменным
        if (readNibble(original, 35) != readNibble(candidate, 35)) {
            return false;
        }

        // 3. Код отказа (ниббл 40 = младший ниббл байта 20) обязан остаться неизменным
        if (readNibble(original, MktFrameSpec::NIB_FAULT_CODE) !=
            readNibble(candidate, MktFrameSpec::NIB_FAULT_CODE)) {
            return false;
        }

        // 4. Повторный анализ должен показать 0 первичных ошибок и чистый ниббл 34
        const DoctorFrameAnalysis check = analyzeFrame(candidate);
        if (!check.busValid || check.primaryLockMask != LOCK_NONE || check.chargerLockNibble != 0) {
            return false;
        }

        return true;
    }

    // Проверка аппаратной безопасности на основе динамических данных и анализа фрейма
    DoctorVerdict evaluateSafety(const String &controllerType,
                                 const BatteryData &dynData,
                                 const DoctorFrameAnalysis &analysis,
                                 const DoctorSafetyLimits &limits,
                                 String &outReason) {
        if (!analysis.busValid) {
            outReason = "Damaged or empty 32-byte BMS frame (all 0x00 / 0xFF).";
            return DoctorVerdict::HARDWARE_FAULT;
        }

        if (controllerType != "STANDARD") {
            outReason = "Unsupported or unknown BMS controller (" + controllerType +
                        "). Write protocol is confirmed only for STANDARD controllers.";
            return DoctorVerdict::UNKNOWN_OR_INSUFFICIENT;
        }

        // Критический код отказа 0xF — запрет восстановления
        if (analysis.faultCodeNibble == MktFrameSpec::FATAL_FAULT_CODE) {
            outReason = "Fatal BMS fault code (0xF) present in nibble 40.";
            return DoctorVerdict::HARDWARE_FAULT;
        }

        // Проверка напряжений 5 ячеек
        float minV = 99.0f;
        float maxV = 0.0f;
        int validCells = 0;

        for (int i = 0; i < 5; ++i) {
            const float v = dynData.cell_voltages[i];
            if (v <= 0.01f) {
                continue;
            }
            ++validCells;
            if (v < minV) minV = v;
            if (v > maxV) maxV = v;

            if (v < limits.minCellVoltageV) {
                char buf[96];
                snprintf(buf, sizeof(buf), "Cell %d critically low (%.3fV < %.2fV).",
                         i + 1, v, limits.minCellVoltageV);
                outReason = String(buf);
                return DoctorVerdict::HARDWARE_FAULT;
            }
            if (v > limits.maxCellVoltageV) {
                char buf[96];
                snprintf(buf, sizeof(buf), "Cell %d overvoltage (%.3fV > %.2fV).",
                         i + 1, v, limits.maxCellVoltageV);
                outReason = String(buf);
                return DoctorVerdict::HARDWARE_FAULT;
            }
        }

        if (validCells < 5) {
            outReason = "Insufficient cell telemetry (expected 5 valid cell voltages).";
            return DoctorVerdict::UNKNOWN_OR_INSUFFICIENT;
        }

        const float imbalance = maxV - minV;
        if (imbalance > limits.maxCellImbalanceV) {
            char buf[96];
            snprintf(buf, sizeof(buf), "Severe cell imbalance (%.3fV > %.2fV).",
                     imbalance, limits.maxCellImbalanceV);
            outReason = String(buf);
            return DoctorVerdict::HARDWARE_FAULT;
        }

        // Проверка температуры (основной датчик temp1; если temp2 активен > 0.1 — проверяем оба)
        auto checkTemp = [&](float t, const char *label) -> bool {
            if (t < limits.minTempC || t > limits.maxTempC) {
                char buf[96];
                snprintf(buf, sizeof(buf), "%s out of safe range (%.1fC, allowed %.1f..%.1fC).",
                         label, t, limits.minTempC, limits.maxTempC);
                outReason = String(buf);
                return false;
            }
            return true;
        };

        if (!checkTemp(dynData.temp1, "Temp1")) {
            return DoctorVerdict::HARDWARE_FAULT;
        }
        if (dynData.temp2 > 0.1f && !checkTemp(dynData.temp2, "Temp2")) {
            return DoctorVerdict::HARDWARE_FAULT;
        }

        // Если нарушены вторичные КС (байт 31), структура верхней области повреждена — не пишем вслепую
        if (analysis.secondaryCsMask != LOCK_NONE) {
            outReason = "Secondary checksum mismatch (CS3/CS4 in byte 31). Frame integrity compromised.";
            return DoctorVerdict::UNKNOWN_OR_INSUFFICIENT;
        }

        // Если первичных признаков программной блокировки нет — лечить нечего
        if (analysis.primaryLockMask == LOCK_NONE) {
            if (analysis.faultCodeNibble != 0) {
                char buf[96];
                snprintf(buf, sizeof(buf),
                         "No charger/CS lock, but non-zero fault code 0x%X in nibble 40.",
                         analysis.faultCodeNibble);
                outReason = String(buf);
                return DoctorVerdict::UNKNOWN_OR_INSUFFICIENT;
            }
            outReason = "Battery frame is healthy and unlocked. No repair needed.";
            return DoctorVerdict::UNKNOWN_OR_INSUFFICIENT;
        }

        outReason = "Software lock confirmed (charger lock / primary checksum mismatch) with healthy cells and temperature.";
        return DoctorVerdict::SOFTWARE_LOCK;
    }

} // namespace MktDoctorCodec

// ============================================================================
// Интеграция с классом MakitaBMS (методы MKT Doctor)
// ============================================================================
// Требует добавления объявлений этих методов в src/MakitaBMS.h (см. инструкцию).

bool MakitaBMS::doctorReadRawFrame(uint8_t outRom[8], uint8_t outFrame[32]) {
    logger("[MKT Doctor] Reading raw 8+32 byte BMS frame...", LOG_LEVEL_INFO);

    digitalWrite(_enable_pin, MKT_PWR_ON);
    delay(MktFrameSpec::DELAY_POWER_STABILIZE_MS);

    // Makita BMS may not emit a standard OneWire presence pulse.
    // Match PocketOBI: attempt the transaction and judge returned data.
    (void)makita.reset();
    delayMicroseconds(400);
    makita.write(0x33);

    for (size_t i = 0; i < MktFrameSpec::ROM_SIZE; ++i) {
        outRom[i] = makita.read();
        delayMicroseconds(90);
    }

    for (size_t i = 0; i < sizeof(MktFrameSpec::CMD_READ_FRAME); ++i) {
        makita.write(MktFrameSpec::CMD_READ_FRAME[i]);
        delayMicroseconds(90);
    }

    for (size_t i = 0; i < MktFrameSpec::FRAME_SIZE; ++i) {
        outFrame[i] = makita.read();
        delayMicroseconds(90);
    }

    digitalWrite(_enable_pin, MKT_PWR_OFF);

    log_hex("[MKT Doctor] ROM: ", outRom, MktFrameSpec::ROM_SIZE);
    log_hex("[MKT Doctor] Frame32: ", outFrame, MktFrameSpec::FRAME_SIZE);

    return MktDoctorCodec::isFramePopulated(outFrame);
}

void MakitaBMS::doctorTransaction33(const uint8_t *payload, uint8_t payloadLen) {
    digitalWrite(_enable_pin, MKT_PWR_ON);
    delay(MktFrameSpec::DELAY_POWER_STABILIZE_MS);

    makita.reset();
    delayMicroseconds(400);
    makita.write(0x33);

    // Вычитываем и отбрасываем 8 байт ROM ID, как требует протокол 0x33
    for (size_t i = 0; i < MktFrameSpec::ROM_SIZE; ++i) {
        (void)makita.read();
        delayMicroseconds(90);
    }

    for (uint8_t i = 0; i < payloadLen; ++i) {
        makita.write(payload[i]);
        delayMicroseconds(90);
    }

    delayMicroseconds(MktFrameSpec::DELAY_POST_WRITE_US);
    digitalWrite(_enable_pin, MKT_PWR_OFF);
}

void MakitaBMS::doctorPowerCycleBus() {
    // PocketOBI protocol.cpp: OFF 100 ms -> ON 150 ms -> OFF.
    // MKT polarity is inverted: LOW=ON, HIGH=OFF.
    digitalWrite(_enable_pin, MKT_PWR_OFF);
    delay(100);
    digitalWrite(_enable_pin, MKT_PWR_ON);
    delay(150);
    digitalWrite(_enable_pin, MKT_PWR_OFF);
}

bool MakitaBMS::doctorWriteAndCommitFrame(const uint8_t frame[32]) {
    (void)frame;
    logger("[MKT Doctor] WRITE DISABLED: simulator/dry-run build only.", LOG_LEVEL_INFO);
    return false;
}

DoctorReport MakitaBMS::doctorDiagnose(BatteryData &data,
                                       SupportedFeatures &features,
                                       const DoctorSafetyLimits &limits) {
    DoctorReport report;

    // 1. Штатное чтение статики для идентификации контроллера (STANDARD / F0513) и модели
    String staticErr = readStaticData(data, features);
    report.controllerType = _controller_type;
    report.model          = data.model;
    if (staticErr.length() > 0) {
        report.verdict = DoctorVerdict::UNKNOWN_OR_INSUFFICIENT;
        report.reason  = staticErr;
        return report;
    }

    // 2. Штатное чтение динамики (напряжения ячеек и температура)
    String dynErr = readDynamicData(data);
    if (dynErr.length() > 0) {
        report.verdict = DoctorVerdict::UNKNOWN_OR_INSUFFICIENT;
        report.reason  = dynErr;
        return report;
    }

    // 3. Чтение и сохранение оригинальной копии 32-байтового блока
    if (!doctorReadRawFrame(report.romId, report.originalFrame)) {
        report.verdict = DoctorVerdict::HARDWARE_FAULT;
        report.reason  = "Failed to read valid 32-byte frame.";
        return report;
    }
    report.hasOriginalFrame = true;

    // 4. Анализ исходного блока и оценка безопасности
    report.beforeAnalysis = MktDoctorCodec::analyzeFrame(report.originalFrame);
    report.verdict = MktDoctorCodec::evaluateSafety(
        _controller_type, data, report.beforeAnalysis, limits, report.reason
    );

    // 5. Если программная блокировка подтверждена — заранее готовим и проверяем блок-кандидат
    if (report.verdict == DoctorVerdict::SOFTWARE_LOCK) {
        MktDoctorCodec::buildCandidateFrame(report.originalFrame, report.candidateFrame);
        if (MktDoctorCodec::validateCandidateFrame(report.originalFrame, report.candidateFrame)) {
            report.hasCandidateFrame = true;
            log_hex("[MKT Doctor] Candidate32 (validated): ", report.candidateFrame, MktFrameSpec::FRAME_SIZE);
        } else {
            report.verdict = DoctorVerdict::UNKNOWN_OR_INSUFFICIENT;
            report.reason  = "Internal error: candidate frame failed pre-flight validation.";
        }
    }

    return report;
}

DoctorReport MakitaBMS::doctorRunRepair(BatteryData &data,
                                        SupportedFeatures &features,
                                        bool confirmWrite,
                                        const DoctorSafetyLimits &limits) {
    DoctorReport report = doctorDiagnose(data, features, limits);

    if (report.verdict != DoctorVerdict::SOFTWARE_LOCK || !report.hasCandidateFrame) {
        if (report.repairStatus == DoctorRepairStatus::NOT_RUN) {
            report.repairStatus = DoctorRepairStatus::DENIED_BY_SAFETY;
        }
        return report;
    }

    if (!confirmWrite) {
        report.repairStatus = DoctorRepairStatus::DRY_RUN_READY;
        report.details = "Diagnostics passed. Pass confirmWrite=true to execute repair.";
        return report;
    }

    // Повторная проверка целостности блока непосредственно перед записью
    if (!MktDoctorCodec::validateCandidateFrame(report.originalFrame, report.candidateFrame)) {
        report.repairStatus = DoctorRepairStatus::ERR_PATCH_VALIDATION;
        report.reason = "Candidate frame integrity check failed before write.";
        return report;
    }

#if !MKT_DOCTOR_ALLOW_FLASH_WRITE
    report.repairStatus = DoctorRepairStatus::DRY_RUN_READY;
    report.details = "Safe mode active (MKT_DOCTOR_ALLOW_FLASH_WRITE=0). Frame prepared and verified, flash write skipped.";
    return report;
#else
    // Fail closed: this integration build is dry-run only.
    if (!doctorWriteAndCommitFrame(report.candidateFrame)) {
        report.repairStatus = DoctorRepairStatus::DRY_RUN_READY;
        report.details = "Dry-run only: no BMS write was attempted.";
        return report;
    }

    // ОБЯЗАТЕЛЬНОЕ повторное чтение и проверка фактического состояния BMS
    uint8_t verifyRom[MktFrameSpec::ROM_SIZE] = {0};
    if (!doctorReadRawFrame(verifyRom, report.verifiedFrame)) {
        report.repairStatus = DoctorRepairStatus::ERR_REREAD_FAILED;
        report.reason = "Write completed, but re-read of 32-byte frame failed.";
        return report;
    }
    report.hasVerifiedFrame = true;
    report.afterAnalysis = MktDoctorCodec::analyzeFrame(report.verifiedFrame);

    // Обновляем данные MKT свежим чтением
    readStaticData(data, features);

    // Успех засчитывается ТОЛЬКО если повторное чтение подтвердило снятие всех первичных блокировок
    if (report.afterAnalysis.busValid &&
        report.afterAnalysis.primaryLockMask == LOCK_NONE &&
        report.afterAnalysis.chargerLockNibble == 0) {
        report.repairStatus = DoctorRepairStatus::VERIFIED_UNLOCKED;
        report.details = "Re-read verified: charger lock cleared and CS0/CS1/CS2 valid.";
    } else {
        report.repairStatus = DoctorRepairStatus::ERR_STILL_LOCKED;
        report.details = "Re-read shows lock or checksum mismatch still present. Remove/reinsert pack before retrying.";
    }

    return report;
#endif
}
