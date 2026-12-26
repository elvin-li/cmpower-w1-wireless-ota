#pragma once

#include <array>
#include <cmath>
#include <cstddef>

#include "esphome/core/automation.h"
#include "esphome/core/component.h"
#include "esphome/components/uart/uart.h"
#include "esphome/components/sensor/sensor.h"
#include "sy7t609_def.h"

namespace esphome {
namespace sy7t609 {

template<typename... Ts> class ResetEnergyAction;
template<typename... Ts> class ResetCalibrationAction;
template<typename... Ts> class CalibrateVoltageAction;
template<typename... Ts> class CalibrateCurrentAction;
template<typename... Ts> class CalibrateGenericAction;
template<typename... Ts> class SaveCalibrationAction;
template<typename... Ts> class ResetAlarmsAction;

class SY7T609_UART;
typedef void (SY7T609_UART::*ActionCallbackFuncPtr)(void);

// 单个测量值的解析函数原型：入参为从回复帧中提取出的 24bit 原始值，返回工程量。
typedef float (*MeasurementParser)(uint32_t raw);

class SY7T609_UART : public PollingComponent, public uart::UARTDevice {
 public:
  // ------------------------------------------------------------------
  // 测量值表项：地址 + 目标传感器（指向成员指针）+ 解析函数 + 最小读取周期
  //
  // min_period_s = 0  表示每个 update() 周期都读；
  // min_period_s > 0  表示该寄存器至少间隔这么多秒才再读一次。
  // 电压/电流/功率/报警位需要实时性，慢变量（温度、频率、功率因数、电量）
  // 降频读取，可显著缩短每轮 UART 占用时间。
  //
  // 新增一种读取数据，只需在 get_measurements_() 中增加一行即可。
  // ------------------------------------------------------------------
  struct Measurement {
    uint16_t addr;
    sensor::Sensor *SY7T609_UART::*sensor_ptr;
    MeasurementParser parse;
    uint16_t min_period_s;
  };

  static constexpr std::size_t MEASUREMENT_COUNT = 9;
  // 动作回调队列深度。动作只由用户按键触发，6 个足够；
  // 使用定长数组而非 std::vector，避免 ESP8266 上的堆碎片。
  static constexpr std::size_t ACTION_QUEUE_SIZE = 6;
  static constexpr float STANDBY_REVERSE_NOISE_FLOOR_W = -0.50f;
  static constexpr uint8_t MAX_ALARM_CFG_RETRIES = 2;

  // ---------------- 传感器 setter（保持原有 YAML 调用兼容）----------------
  void set_power_factor_sensor(sensor::Sensor *s) { power_factor_sensor_ = s; }
  void set_voltage_sensor(sensor::Sensor *s) { voltage_sensor_ = s; }
  void set_current_sensor(sensor::Sensor *s) { current_sensor_ = s; }
  void set_power_sensor(sensor::Sensor *s) { power_sensor_ = s; }
  void set_power_reactive_sensor(sensor::Sensor *s) { power_reactive_sensor_ = s; }
  void set_energy_sensor(sensor::Sensor *s) { energy_sensor_ = s; }
  void set_frequency_sensor(sensor::Sensor *s) { frequency_sensor_ = s; }
  void set_temperature_sensor(sensor::Sensor *s) { temperature_sensor_ = s; }
  void set_alarm_status_sensor(sensor::Sensor *s) { alarm_status_sensor_ = s; }
  void set_alarm_thresholds(float vmin, float vmax, float imax, float pmax, float tmax) {
    alarm_vmin_ = vmin;
    alarm_vmax_ = vmax;
    alarm_imax_ = imax;
    alarm_pmax_ = pmax;
    alarm_tmax_ = tmax;
  }
  void set_alarm_hold_count(uint8_t count) { alarm_hold_count_ = count; }
  void set_power_deadband(float deadband_w) {
    power_deadband_ = (std::isfinite(deadband_w) && deadband_w >= 0.0f) ? deadband_w : 0.0f;
  }

  float power_deadband() const { return power_deadband_; }
  bool are_alarms_configured() const { return alarms_configured_; }

  void setup() override;
  void loop() override;
  void update() override;
  void dump_config() override;

 protected:
  // ---------------- 测量值表 ----------------
  // 表放在 flash，按下标把单项拷到栈上返回（说明见 .cpp）。
  static Measurement get_measurements_(std::size_t index);

  // ---------------- 读取流程（表驱动）----------------
  bool is_due_(std::size_t index, uint32_t now) const;   // 该表项是否到达最小读取周期
  bool seek_next_active_(std::size_t from, uint32_t now); // 找到下一个待读表项
  void start_current_read_();                             // 发起当前表项的读取
  void advance_read_();                                   // 推进到下一项或结束
  void publish_current_(uint32_t raw);                    // 发布当前表项的解析结果
  void invalidate_cached_read_(uint16_t addr);            // 让某个寄存器下一轮立即重读
  float sanitize_active_power_(float watts) const;        // 滤除空载零点漂移负功率（保留真实反向功率）

  // ---------------- 帧接收 ----------------
  void drain_rx_();          // 清空 MCU 接收缓冲
  void reset_rx_();          // 清空接收缓冲 + 帧组装状态
  bool frame_checksum_ok_() const;
  void resync_frame_();      // 校验和失败时丢弃一字节继续寻找帧头
  uint32_t extract_frame_data_() const;  // 取出 24bit 数据（低字节在前）
  void on_transaction_ok_();
  void on_transaction_failed_();

  // ---------------- 寄存器读写 ----------------
  void uartSendReadCmd(uint16_t addr);
  void uartSendWriteCmd(uint16_t addr, uint32_t value);
  bool readRegisterBlocking_(uint16_t addr, uint32_t &value,
                             uint32_t timeout_ms = SSI_RESPONSE_TIMEOUT_MS);
  bool waitCalibrationDone_(uint32_t calibration_mask, uint32_t timeout_ms = 5000);

  // ---------------- 动作实现 ----------------
  void reset_energy_();       // 清除电能计数
  void reset_calibration_();  // 把固定校准值（def.h）写回芯片并存 flash

  // 自动校准：写"真实值"到对应 TARGET 寄存器 -> 发校准命令 -> 芯片反算增益 -> 存 flash
  void calibrate_voltage_();  // 依据 pending_cal_voltage_（实际电压 V）校准 VGAIN
  void calibrate_current_();  // 依据 pending_cal_current_（实际电流 A）校准 IGAIN
  // 通用校准：命令码 / 目标寄存器 / 寄存器值 全部由 YAML 提供，
  // 用于按数据手册做功率、相位补偿等高级校准（不硬编码未验证的命令码）。
  void calibrate_generic_();
  void save_calibration_();   // 仅发送 SAVE_TO_FLASH
  void reset_alarms_();
  void configureAlarms_();

  // ---------------- 测量值解析函数（静态，无状态）----------------
  static float parse_milli_(uint32_t raw);        // 原始值 / 1000
  static float parse_signed_milli_(uint32_t raw); // 24bit 有符号 -> 保留正负 / 1000
  static float parse_raw_(uint32_t raw);          // 原始值直接返回

  // ---------------- 动作回调队列 ----------------
  bool addActionCallBack(ActionCallbackFuncPtr ptrFunc);
  void handleActionCallback();
  bool isNeedHandleActionCallback() const { return action_count_ != 0; }

  template<std::size_t SIZE> static uint8_t checksum(const std::array<uint8_t, SIZE> &array) {
    uint8_t sum = 0;
    for (std::size_t i = 0; i + 1 < SIZE; i++) {
      sum += array[i];
    }
    return ~sum + 1;
  }

 protected:
  // 友元动作
  template<typename... Ts> friend class ResetEnergyAction;
  template<typename... Ts> friend class ResetCalibrationAction;
  template<typename... Ts> friend class CalibrateVoltageAction;
  template<typename... Ts> friend class CalibrateCurrentAction;
  template<typename... Ts> friend class CalibrateGenericAction;
  template<typename... Ts> friend class SaveCalibrationAction;
  template<typename... Ts> friend class ResetAlarmsAction;

  // 运行状态
  ProcessState m_state{ProcessState::IDLE};
  std::size_t read_index_{0};
  uint32_t request_sent_ms_{0};
  // 每个表项最近一次成功读取的时间戳（0 = 尚未读过，立即可读）
  std::array<uint32_t, MEASUREMENT_COUNT> last_read_ms_{};

  // 回复帧组装缓冲
  std::array<uint8_t, SSI_UART_READ_RECV_PKG_SIZE> rx_buf_{};
  std::size_t rx_len_{0};
  uint8_t error_count_{0};
  bool warning_active_{false};
  bool alarms_configured_{false};
  uint8_t alarm_cfg_retries_{0};

  // 校准动作待处理参数（在 Action::play 中写入，延迟到回调队列执行）
  float pending_cal_voltage_{0.0f};   // 实际电压 (V)
  float pending_cal_current_{0.0f};   // 实际电流 (A)
  uint16_t pending_cal_addr_{ADDR_ERROR};  // 通用校准目标寄存器
  uint32_t pending_cal_value_{0};          // 通用校准写入值（原始寄存器值）
  uint32_t pending_cal_command_{CMD_NONE}; // 通用校准命令码

  // 传感器
  sensor::Sensor *power_factor_sensor_{nullptr};
  sensor::Sensor *voltage_sensor_{nullptr};
  sensor::Sensor *current_sensor_{nullptr};
  sensor::Sensor *power_sensor_{nullptr};
  sensor::Sensor *power_reactive_sensor_{nullptr};
  sensor::Sensor *energy_sensor_{nullptr};
  sensor::Sensor *frequency_sensor_{nullptr};
  sensor::Sensor *temperature_sensor_{nullptr};
  sensor::Sensor *alarm_status_sensor_{nullptr};
  float alarm_vmin_{175.0f};
  float alarm_vmax_{250.0f};
  float alarm_imax_{10.0f};
  float alarm_pmax_{2200.0f};
  float alarm_tmax_{85.0f};
  float power_deadband_{0.05f};
  uint8_t alarm_hold_count_{4};

 private:
  std::array<ActionCallbackFuncPtr, ACTION_QUEUE_SIZE> action_queue_{};
  uint8_t action_count_{0};
};

// ============================================================================
// Actions
// ============================================================================
template<typename... Ts> class ResetEnergyAction : public Action<Ts...> {
 public:
  ResetEnergyAction(SY7T609_UART *parent) : parent_(parent) {}
  void play(const Ts &...) override { this->parent_->addActionCallBack(&SY7T609_UART::reset_energy_); }
 protected:
  SY7T609_UART *parent_;
};

template<typename... Ts> class ResetCalibrationAction : public Action<Ts...> {
 public:
  ResetCalibrationAction(SY7T609_UART *parent) : parent_(parent) {}
  void play(const Ts &...) override { this->parent_->addActionCallBack(&SY7T609_UART::reset_calibration_); }
 protected:
  SY7T609_UART *parent_;
};

// 电压校准：传入实际电压（单位 V），芯片据此校准 VGAIN
template<typename... Ts> class CalibrateVoltageAction : public Action<Ts...> {
 public:
  CalibrateVoltageAction(SY7T609_UART *parent) : parent_(parent) {}
  TEMPLATABLE_VALUE(float, value)
  void play(const Ts &...x) override {
    this->parent_->pending_cal_voltage_ = this->value_.value(x...);
    this->parent_->addActionCallBack(&SY7T609_UART::calibrate_voltage_);
  }
 protected:
  SY7T609_UART *parent_;
};

// 电流校准：传入实际电流（单位 A），芯片据此校准 IGAIN
template<typename... Ts> class CalibrateCurrentAction : public Action<Ts...> {
 public:
  CalibrateCurrentAction(SY7T609_UART *parent) : parent_(parent) {}
  TEMPLATABLE_VALUE(float, value)
  void play(const Ts &...x) override {
    this->parent_->pending_cal_current_ = this->value_.value(x...);
    this->parent_->addActionCallBack(&SY7T609_UART::calibrate_current_);
  }
 protected:
  SY7T609_UART *parent_;
};

// 通用校准：命令码 / 目标寄存器 / 写入值均由 YAML 指定（按数据手册）
template<typename... Ts> class CalibrateGenericAction : public Action<Ts...> {
 public:
  CalibrateGenericAction(SY7T609_UART *parent) : parent_(parent) {}
  TEMPLATABLE_VALUE(uint32_t, command)
  TEMPLATABLE_VALUE(uint32_t, target_register)
  TEMPLATABLE_VALUE(uint32_t, value)
  void play(const Ts &...x) override {
    this->parent_->pending_cal_command_ = this->command_.value(x...);
    this->parent_->pending_cal_addr_ = static_cast<uint16_t>(this->target_register_.value(x...));
    this->parent_->pending_cal_value_ = this->value_.value(x...) & 0xFFFFFF;
    this->parent_->addActionCallBack(&SY7T609_UART::calibrate_generic_);
  }
 protected:
  SY7T609_UART *parent_;
};

// 手动保存校准到 flash
template<typename... Ts> class SaveCalibrationAction : public Action<Ts...> {
 public:
  SaveCalibrationAction(SY7T609_UART *parent) : parent_(parent) {}
  void play(const Ts &...) override { this->parent_->addActionCallBack(&SY7T609_UART::save_calibration_); }
 protected:
  SY7T609_UART *parent_;
};

template<typename... Ts> class ResetAlarmsAction : public Action<Ts...> {
 public:
  ResetAlarmsAction(SY7T609_UART *parent) : parent_(parent) {}
  void play(const Ts &...) override { this->parent_->addActionCallBack(&SY7T609_UART::reset_alarms_); }
 protected:
  SY7T609_UART *parent_;
};

}  // namespace sy7t609
}  // namespace esphome
