#pragma once
#include <cstdint>

namespace esphome {
namespace sy7t609 {

// ============================================================================
// 校准 / 缩放寄存器固定值
// reset_calibration 动作会把这些值写回芯片并存入 flash。
// 如需修改校准，直接改这里的常量即可（更复杂的运行时校准放在工程版本中实现）。
// ============================================================================
constexpr uint32_t DEFAULT_ISCALE       = 0x00F230;
constexpr uint32_t DEFAULT_VSCALE       = 0x0A2D78;
constexpr uint32_t DEFAULT_PSCALE       = 0x027703;
constexpr uint32_t DEFAULT_ACCUM        = 0x001A2C;
constexpr uint32_t DEFAULT_IRMS_TARGET  = 0x0003E8;
constexpr uint32_t DEFAULT_VRMS_TARGET  = 0x035B60;
constexpr uint32_t DEFAULT_POWER_TARGET = 0x01D4C0;
constexpr uint32_t DEFAULT_CONTROL      = 0x001817;
constexpr uint32_t DEFAULT_BUCKETH      = 0x000247;
constexpr uint32_t DEFAULT_BUCKETL      = 0xD5AEE6;  // 当前 CMPOWER 插排实测校准数据
constexpr uint32_t DEFAULT_IGAIN        = 0x43DF0D;  // 使用万用表校准的数据
constexpr uint32_t DEFAULT_VGAIN        = 0x208155;

// ============================================================================
// SSI 协议常量
// ============================================================================
constexpr uint8_t SSI_HEADER               = 0xAA;
constexpr uint8_t SSI_DEFAULT_FRAME_SIZE   = 3;
constexpr uint8_t SSI_MAX_PAYLOAD_SIZE     = 7;
constexpr uint8_t SSI_READ_PAYLOAD_SIZE    = 4;
constexpr uint8_t SSI_REPLY_PAYLOAD_SIZE   = 3;
constexpr uint8_t SSI_WRITE_PAYLOAD_SIZE   = 7;
constexpr uint8_t SSI_UART_READ_SEND_PKG_SIZE  = SSI_DEFAULT_FRAME_SIZE + SSI_READ_PAYLOAD_SIZE;
constexpr uint8_t SSI_UART_WRITE_SEND_PKG_SIZE = SSI_DEFAULT_FRAME_SIZE + SSI_WRITE_PAYLOAD_SIZE;
constexpr uint8_t SSI_UART_READ_RECV_PKG_SIZE  = SSI_DEFAULT_FRAME_SIZE + SSI_REPLY_PAYLOAD_SIZE;

// ============================================================================
// SSI 时序常量
// 9600 8N1 下 6 字节回复约 6.3ms；250ms 超时留出充足余量，
// 同时保证单个寄存器无响应时不会拖垮整轮轮询。
// ============================================================================
constexpr uint32_t SSI_RESPONSE_TIMEOUT_MS = 250;
// 连续失败达到该次数后才上报组件 warning，避免偶发丢帧就点亮故障状态。
constexpr uint8_t SSI_ERROR_THRESHOLD = 3;
// 写寄存器之后芯片需要的最小消化时间。
constexpr uint32_t SSI_WRITE_SETTLE_MS = 20;

// ============================================================================
// SSI 命令字
// ============================================================================
constexpr uint8_t CMD_SELECT_REGISTER_ADDRESS = 0xA3;
constexpr uint8_t CMD_READ_REGITSTER_3BYTES   = 0xE3;
constexpr uint8_t CMD_WRITE_RETISTER_3BYTES   = 0xD3;

// ============================================================================
// 寄存器地址表
// ============================================================================
enum sy7t609_register_map {
    ADDR_COMMAND       = 0x0000,
    ADDR_CONTROL       = 0x0006,
    ADDR_ALARMS        = 0x0015,
    // Metering Address
    ADDR_CTEMP         = 0x0027,
    ADDR_VAVG          = 0x002D,
    ADDR_IAVG          = 0x0030,
    ADDR_VRMS          = 0x0033,
    ADDR_IRMS          = 0x0036,
    ADDR_POWER         = 0x0039,
    ADDR_VAR           = 0x003C,
    ADDR_FREQUENCY     = 0x0042,
    ADDR_PF            = 0x0048,
    ADDR_EPPCNT        = 0x0069,  // Positive Active Energy Count
    // Alarm configuration
    ADDR_ALARM_STICKY  = 0x00B7,
    ADDR_ALARM_RESET   = 0x00BD,
    // Calibration Address
    ADDR_BUCKETL       = 0x00C0,
    ADDR_BUCKETH       = 0x00C3,
    ADDR_IGAIN         = 0x00D5,
    ADDR_VGAIN         = 0x00D8,
    ADDR_ISCALE        = 0x00ED,
    ADDR_VSCALE        = 0x00F0,
    ADDR_PSCALE        = 0x00F3,
    ADDR_ACCUM         = 0x0105,
    ADDR_IAVG_TARGET   = 0x0111,
    ADDR_VAVG_TARGET   = 0x0114,
    ADDR_IRMS_TARGET   = 0x0117,
    ADDR_VRMS_TARGET   = 0x011A,
    ADDR_POWER_TARGET  = 0x011D,
    ADDR_VMIN_TH       = 0x013B,
    ADDR_VMAX_TH       = 0x013E,
    ADDR_IMAX_TH       = 0x0144,
    ADDR_PMAX_TH       = 0x0147,
    ADDR_TMAX_TH       = 0x014D,
    ADDR_VMIN_HOLD     = 0x015C,
    ADDR_IMAX_HOLD     = 0x015F,
    ADDR_PMAX_HOLD     = 0x0162,
    ADDR_TMAX_HOLD     = 0x0165,
    ADDR_ERROR         = 0x0FFF
};

// ============================================================================
// ALARMS (0x0015) 位定义
// YAML 侧的 lambda 请直接引用这些常量（sy7t609::ALARM_xxx），
// 不要再手写 (1u << n)，否则两处会各自漂移。
// ============================================================================
constexpr uint32_t ALARM_OVERTEMP    = 1u << 22;
constexpr uint32_t ALARM_OVERVOLT    = 1u << 8;
constexpr uint32_t ALARM_UNDERVOLT   = 1u << 7;
constexpr uint32_t ALARM_OVERCURRENT = 1u << 6;
constexpr uint32_t ALARM_OVERPOWER   = 1u << 5;
constexpr uint32_t ALARM_PROTECTION_MASK =
    ALARM_OVERTEMP | ALARM_OVERVOLT | ALARM_UNDERVOLT |
    ALARM_OVERCURRENT | ALARM_OVERPOWER;

// ============================================================================
// COMMAND 寄存器命令码
// ============================================================================
enum command_register_code {
    CMD_NONE                       = 0x000000,
    CMD_REG_CLEAR_ENGERGY_COUNTERS = 0xEC0000,  // 清除所有电能计数器
    CMD_REG_SOFT_RESET             = 0xBD0000,  // 软复位
    CMD_REG_SAVE_TO_FLASH          = 0xACC200,  // 保存当前寄存器到 flash
    // ---- 自动校准命令（0xCA 前缀，低 16 位为校准目标位掩码）----
    // 下面两个命令码来自设备原厂固件，已确认可用。
    CMD_REG_CALIBRATION_VOLTAGE    = 0xCA0020,  // 电压增益自动校准（依据 VRMS_TARGET 计算 VGAIN）
    CMD_REG_CALIBRATION_CURRENT    = 0xCA0010   // 电流增益自动校准（依据 IRMS_TARGET 计算 IGAIN）
};

// 自动校准命令的公共前缀；只允许 0xCA 前缀的命令走通用校准动作。
constexpr uint32_t CMD_CALIBRATION_PREFIX      = 0xCA0000;
constexpr uint32_t CMD_CALIBRATION_PREFIX_MASK = 0xFF0000;
// 校准目标位掩码（命令码低 16 位），用于轮询 COMMAND 判断校准是否完成。
constexpr uint32_t CMD_CALIBRATION_TARGET_MASK = 0x00FFFF;

// ============================================================================
// SSI 回复码
// ============================================================================
enum sy7t609_reply_code {
    REPLY_ACK_WITH_DATA           = 0xAA,
    REPLY_AUTO_REPORTING_HEADER   = 0xAE,
    REPLY_ACK_WITHOUT_DATA        = 0xAD,
    REPLY_NEGATIVE_ACK            = 0xB0,
    REPLY_COMMAND_NOT_IMPLEMENTED = 0xBC,
    REPLY_CHECKSUM_FAILED         = 0xBD,
    REPLY_BUFFER_OVERFLOW         = 0xBF
};

// ============================================================================
// 内部读取状态机（仅用于读取测量值的轮询；写操作为同步执行，不占用此状态）
// ============================================================================
enum class ProcessState : uint8_t {
    IDLE = 0,   // 空闲，可发起新一轮读取
    READING,    // 正在等待某个寄存器的读取回复
};

} //sy7t609
} //esphome
