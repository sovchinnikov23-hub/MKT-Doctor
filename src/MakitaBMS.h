// src/MakitaBMS.h - ФИНАЛЬНАЯ ВЕРСИЯ

#ifndef MAKITA_BMS_H
#define MAKITA_BMS_H

#include <Arduino.h>
#include <functional>
#include "OneWireMakita.h"

// Определяем уровни логирования для более гибкой отладки
enum LogLevel { 
    LOG_LEVEL_NONE,  // Ничего не выводить
    LOG_LEVEL_INFO,  // Только основные события и ошибки
    LOG_LEVEL_DEBUG  // Детальный вывод с HEX-дампами
};

// Определяем тип для функции обратного вызова (callback), которая будет отправлять логи
using LogCallback = std::function<void(const String&, LogLevel)>;

// Структура для хранения ЧИСТЫХ данных
struct BatteryData {
    String model = "N/A";
    int charge_cycles = 0;
    String lock_status = "N/A";
    String status_code = "00";
    float pack_voltage = 0.0;
    float cell_voltages[5] = {0.0};
    float cell_diff = 0.0;
    float temp1 = 0.0, temp2 = 0.0;
    String mfg_date = "N/A";
    String capacity = "N/A", battery_type = "";
    String rom_id = "";
};

// Структура для хранения информации о том, какие функции поддерживает данный аккумулятор
struct SupportedFeatures {
    bool read_dynamic = false;
    bool led_test = false;
    bool clear_errors = false;
};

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

    uint8_t romId[8]            = {0};
    uint8_t originalFrame[32]  = {0};
    uint8_t candidateFrame[32] = {0};
    uint8_t verifiedFrame[32]  = {0};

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

// Основной класс, инкапсулирующий всю логику работы с BMS
class MakitaBMS {
public:
    MakitaBMS(uint8_t onewire_pin, uint8_t enable_pin);
    void setLogCallback(LogCallback callback);
    void setLogLevel(LogLevel level);

    bool isPresent();
    String readStaticData(BatteryData &data, SupportedFeatures &features);
    String readDynamicData(BatteryData &data);
    String ledTest(bool on);
    String clearErrors();
    String resetMessage();

    // MKT Doctor: diagnosis and safe dry-run candidate preparation.
    DoctorReport doctorDiagnose(BatteryData &data, SupportedFeatures &features,
                                const DoctorSafetyLimits &limits = DoctorSafetyLimits());
    DoctorReport doctorRunRepair(BatteryData &data, SupportedFeatures &features,
                                 bool confirmWrite = false,
                                 const DoctorSafetyLimits &limits = DoctorSafetyLimits());

private:
    bool doctorReadRawFrame(uint8_t outRom[8], uint8_t outFrame[32]);
    void doctorTransaction33(const uint8_t *payload, uint8_t payloadLen);
    void doctorPowerCycleBus();
    bool doctorWriteAndCommitFrame(const uint8_t frame[32]);
    OneWireMakita makita;
    uint8_t _enable_pin;
    String _controller_type = "UNKNOWN";
    bool _is_identified = false;
    LogCallback _log;
    LogLevel _logLevel = LOG_LEVEL_DEBUG;
    
    

    byte _response_buf[64];
    void sendCmd(const byte* cmd_data, int len);
    bool readResponse(int len);

    void cmd_and_read_33(const byte* cmd, uint8_t cmd_len, byte* rsp, uint8_t rsp_len);
    void cmd_and_read_cc(const byte* cmd, uint8_t cmd_len, byte* rsp, uint8_t rsp_len);
    
    byte nibble_swap(byte b);
    String getModel();
    String getF0513Model();

    void logger(const String& message, LogLevel level); 
    void log_hex(const String& prefix, const byte* data, int len);
};

#endif
