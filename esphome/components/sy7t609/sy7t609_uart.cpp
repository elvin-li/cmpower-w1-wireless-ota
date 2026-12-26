#include "sy7t609_uart.h"
#include "esphome/core/hal.h"
#include "esphome/core/log.h"
#include <algorithm>
#include <cmath>

namespace esphome {
namespace sy7t609 {

static const char *const TAG = "sy7t609";

// ============================================================================
// 测量值解析函数
// ============================================================================
float SY7T609_UART::parse_milli_(uint32_t raw) {
  return raw / 1000.0f;
}

// 24bit 二进制补码：保留正负号。
// 正值=正向（用电/吸收），负值=反向（回馈电网/光伏倒送、容性无功）。
float SY7T609_UART::parse_signed_milli_(uint32_t raw) {
  int32_t v = (raw >= 0x800000) ? (static_cast<int32_t>(raw) - 0x01000000) : static_cast<int32_t>(raw);
  return static_cast<float>(v) / 1000.0f;
}

float SY7T609_UART::parse_raw_(uint32_t raw) {
  return static_cast<float>(raw);
}

float SY7T609_UART::sanitize_active_power_(float watts) const {
  if (!std::isfinite(watts))
    return watts;
  // SY7T609 空载待机时模拟前端零点热漂会产生 ±20~40 mW 伪值（如 0xFFFFEC = -0.02 W）。
  // 将 [-0.50 W, +power_deadband) 零点噪声带钳位为 0.0f，同时保留 <-0.50 W 的真实反向功率。
  if (watts >= STANDBY_REVERSE_NOISE_FLOOR_W && watts < this->power_deadband_)
    return 0.0f;
  return watts;
}

// ============================================================================
// 测量值注册表（表驱动核心）
// 想新增一种读取数据：在此表加一行 + 在 .h 增加成员/ setter + 在 sensor.py 注册即可。
//
// 第 4 列 = 最小读取周期（秒），0 表示每轮都读。
// 报警位与电压/电流/功率关系到保护与自动关机，必须每轮读；
// 电量按增量累加、温度/频率/功率因数变化缓慢，降频读取即可。
// ============================================================================
// 表放在 flash（PROGMEM），不占 DRAM。ESP8266 不能对 flash 做 8 位或 16 位的直接读取，
// 只能经本函数把整项拷到栈上再用；不要在别处直接访问 TABLE[i]。
SY7T609_UART::Measurement SY7T609_UART::get_measurements_(std::size_t index) {
  static const Measurement TABLE[] PROGMEM = {
      {ADDR_ALARMS,    &SY7T609_UART::alarm_status_sensor_,   &SY7T609_UART::parse_raw_,           0},
      {ADDR_VRMS,      &SY7T609_UART::voltage_sensor_,        &SY7T609_UART::parse_milli_,         0},
      {ADDR_IRMS,      &SY7T609_UART::current_sensor_,        &SY7T609_UART::parse_milli_,         0},
      {ADDR_POWER,     &SY7T609_UART::power_sensor_,          &SY7T609_UART::parse_signed_milli_,  0},
      {ADDR_EPPCNT,    &SY7T609_UART::energy_sensor_,         &SY7T609_UART::parse_raw_,          30},
      {ADDR_PF,        &SY7T609_UART::power_factor_sensor_,   &SY7T609_UART::parse_signed_milli_, 30},
      {ADDR_VAR,       &SY7T609_UART::power_reactive_sensor_, &SY7T609_UART::parse_signed_milli_, 30},
      {ADDR_FREQUENCY, &SY7T609_UART::frequency_sensor_,      &SY7T609_UART::parse_milli_,        30},
      {ADDR_CTEMP,     &SY7T609_UART::temperature_sensor_,    &SY7T609_UART::parse_milli_,        60},
  };
  static_assert(sizeof(TABLE) / sizeof(TABLE[0]) == MEASUREMENT_COUNT,
                "measurement table size must equal MEASUREMENT_COUNT");
  Measurement m{};
  progmem_memcpy(&m, &TABLE[index], sizeof(m));
  return m;
}

// ============================================================================
// 生命周期
// ============================================================================
void SY7T609_UART::setup() {
  // 只清理 MCU UART 缓冲，不软复位计量芯片。
  // SY7T609 软复位会清除运行中的电能计数，导致累计量在 ESP 重启时断档。
  this->reset_rx_();
  this->configureAlarms_();
}

void SY7T609_UART::loop() {
  this->handleActionCallback();

  const uint32_t now = millis();

  // 未在等待回复：丢弃一切意外数据，避免污染下一次读取。
  if (this->m_state != ProcessState::READING) {
    if (this->available() > 0 || this->rx_len_ != 0) {
      this->reset_rx_();
    }
    return;
  }

  // 增量组装回复帧，以 0xAA 帧头重新同步。
  // 旧实现要求 available() 精确等于 6，任何多余/残缺字节都会把状态机卡到超时。
  uint8_t byte = 0;
  while (this->rx_len_ < SSI_UART_READ_RECV_PKG_SIZE && this->available() > 0 &&
         this->read_byte(&byte)) {
    if (this->rx_len_ == 0 && byte != REPLY_ACK_WITH_DATA) {
      continue;  // 帧头之前的杂散字节
    }
    this->rx_buf_[this->rx_len_++] = byte;
  }

  if (this->rx_len_ == SSI_UART_READ_RECV_PKG_SIZE) {
    if (this->frame_checksum_ok_()) {
      const uint32_t raw = this->extract_frame_data_();
      this->rx_len_ = 0;
      this->on_transaction_ok_();
      this->publish_current_(raw);
      this->advance_read_();
      return;
    }
    ESP_LOGW(TAG, "register 0x%04X: bad checksum, resyncing",
             static_cast<unsigned>(get_measurements_(this->read_index_).addr));
    this->resync_frame_();
  }

  // 超时兜底：单个寄存器无响应时跳过它，不让整轮轮询卡死。
  if (now - this->request_sent_ms_ > SSI_RESPONSE_TIMEOUT_MS) {
    ESP_LOGW(TAG, "register 0x%04X: response timeout (%u bytes buffered)",
             static_cast<unsigned>(get_measurements_(this->read_index_).addr),
             static_cast<unsigned>(this->rx_len_));
    this->reset_rx_();
    this->on_transaction_failed_();
    this->advance_read_();
  }
}

void SY7T609_UART::update() {
  if (this->m_state != ProcessState::IDLE || this->isNeedHandleActionCallback()) {
    ESP_LOGD(TAG, "skip update, state[%d], actionQueue[%u]", static_cast<int>(this->m_state),
             static_cast<unsigned>(this->action_count_));
    return;
  }
  // 冷上电若 ESP8266 早于 SY7T609 POR 就绪，最多补写 2 次原生保护阈值寄存器
  if (!this->alarms_configured_ && this->alarm_cfg_retries_ < MAX_ALARM_CFG_RETRIES) {
    this->alarm_cfg_retries_++;
    this->configureAlarms_();
  }
  if (this->seek_next_active_(0, millis())) {
    this->start_current_read_();
  }
}

void SY7T609_UART::dump_config() {
  ESP_LOGCONFIG(TAG, "SY7T609:");
  ESP_LOGCONFIG(TAG, "  Update interval: %u ms", static_cast<unsigned>(this->get_update_interval()));
  ESP_LOGCONFIG(TAG, "  Alarm thresholds: %.0f-%.0f V, %.1f A, %.0f W, %.0f C, hold=%u, deadband=%.3f W",
                this->alarm_vmin_, this->alarm_vmax_, this->alarm_imax_, this->alarm_pmax_,
                this->alarm_tmax_, static_cast<unsigned>(this->alarm_hold_count_),
                this->power_deadband_);
  LOG_SENSOR("  ", "Voltage", this->voltage_sensor_);
  LOG_SENSOR("  ", "Current", this->current_sensor_);
  LOG_SENSOR("  ", "Power", this->power_sensor_);
  LOG_SENSOR("  ", "Reactive power", this->power_reactive_sensor_);
  LOG_SENSOR("  ", "Power factor", this->power_factor_sensor_);
  LOG_SENSOR("  ", "Energy", this->energy_sensor_);
  LOG_SENSOR("  ", "Frequency", this->frequency_sensor_);
  LOG_SENSOR("  ", "Chip temperature", this->temperature_sensor_);
  LOG_SENSOR("  ", "Alarm status", this->alarm_status_sensor_);
}

// ============================================================================
// 读取流程（表驱动 + 分级周期）
// ============================================================================
bool SY7T609_UART::is_due_(std::size_t index, uint32_t now) const {
  const Measurement m = get_measurements_(index);
  if (m.min_period_s == 0) {
    return true;
  }
  const uint32_t last = this->last_read_ms_[index];
  if (last == 0) {
    return true;  // 尚未读过
  }
  return (now - last) >= static_cast<uint32_t>(m.min_period_s) * 1000UL;
}

bool SY7T609_UART::seek_next_active_(std::size_t from, uint32_t now) {
  for (std::size_t i = from; i < MEASUREMENT_COUNT; i++) {
    if (this->*(get_measurements_(i).sensor_ptr) != nullptr && this->is_due_(i, now)) {
      this->read_index_ = i;
      return true;
    }
  }
  return false;
}

void SY7T609_UART::start_current_read_() {
  this->reset_rx_();
  this->uartSendReadCmd(get_measurements_(this->read_index_).addr);
  this->request_sent_ms_ = millis();
  this->m_state = ProcessState::READING;
}

void SY7T609_UART::advance_read_() {
  if (this->seek_next_active_(this->read_index_ + 1, millis())) {
    this->start_current_read_();
  } else {
    this->m_state = ProcessState::IDLE;
    this->read_index_ = 0;
  }
}

void SY7T609_UART::invalidate_cached_read_(uint16_t addr) {
  for (std::size_t i = 0; i < MEASUREMENT_COUNT; i++) {
    if (get_measurements_(i).addr == addr) {
      this->last_read_ms_[i] = 0;
      return;
    }
  }
}

void SY7T609_UART::publish_current_(uint32_t raw) {
  const Measurement m = get_measurements_(this->read_index_);
  sensor::Sensor *target = this->*(m.sensor_ptr);
  const uint32_t stamp = millis();
  this->last_read_ms_[this->read_index_] = (stamp == 0) ? 1UL : stamp;
  if (target != nullptr) {
    float val = m.parse(raw);
    if (m.addr == ADDR_POWER) {
      val = this->sanitize_active_power_(val);
    }
    target->publish_state(val);
  }
}

// ============================================================================
// 帧接收
// ============================================================================
void SY7T609_UART::drain_rx_() {
  while (this->available() > 0) {
    this->read();
    yield();
  }
}

void SY7T609_UART::reset_rx_() {
  this->drain_rx_();
  this->rx_len_ = 0;
}

bool SY7T609_UART::frame_checksum_ok_() const {
  return checksum<SSI_UART_READ_RECV_PKG_SIZE>(this->rx_buf_) ==
         this->rx_buf_[SSI_UART_READ_RECV_PKG_SIZE - 1];
}

void SY7T609_UART::resync_frame_() {
  // 丢弃当前帧头，向后寻找下一个可能的帧头，保留已收到的尾部字节。
  std::size_t start = 1;
  while (start < this->rx_len_ && this->rx_buf_[start] != REPLY_ACK_WITH_DATA) {
    start++;
  }
  if (start >= this->rx_len_) {
    this->rx_len_ = 0;
    return;
  }
  const std::size_t remaining = this->rx_len_ - start;
  for (std::size_t i = 0; i < remaining; i++) {
    this->rx_buf_[i] = this->rx_buf_[start + i];
  }
  this->rx_len_ = remaining;
}

uint32_t SY7T609_UART::extract_frame_data_() const {
  return (static_cast<uint32_t>(this->rx_buf_[4]) << 16) |
         (static_cast<uint32_t>(this->rx_buf_[3]) << 8) |
         static_cast<uint32_t>(this->rx_buf_[2]);
}

void SY7T609_UART::on_transaction_ok_() {
  this->error_count_ = 0;
  if (this->warning_active_) {
    this->warning_active_ = false;
    this->status_clear_warning();
    ESP_LOGI(TAG, "meter communication restored");
  }
}

void SY7T609_UART::on_transaction_failed_() {
  if (this->error_count_ < 0xFF) {
    this->error_count_++;
  }
  if (this->error_count_ >= SSI_ERROR_THRESHOLD && !this->warning_active_) {
    this->warning_active_ = true;
    this->status_set_warning(LOG_STR("no valid reply from SY7T609"));
  }
}

// ============================================================================
// SSI 读写
// ============================================================================
void SY7T609_UART::uartSendReadCmd(uint16_t addr) {
  std::array<uint8_t, SSI_UART_READ_SEND_PKG_SIZE> data{};
  data[0] = SSI_HEADER;
  data[1] = SSI_UART_READ_SEND_PKG_SIZE;
  data[2] = CMD_SELECT_REGISTER_ADDRESS;
  data[3] = addr & 0xFF;
  data[4] = (addr >> 8) & 0xFF;
  data[5] = CMD_READ_REGITSTER_3BYTES;
  data[6] = checksum<SSI_UART_READ_SEND_PKG_SIZE>(data);

  this->write_array(data);
  this->flush();
  delay(0);
}

void SY7T609_UART::uartSendWriteCmd(uint16_t addr, uint32_t value) {
  std::array<uint8_t, SSI_UART_WRITE_SEND_PKG_SIZE> data{};
  data[0] = SSI_HEADER;
  data[1] = SSI_UART_WRITE_SEND_PKG_SIZE;
  data[2] = CMD_SELECT_REGISTER_ADDRESS;
  data[3] = addr & 0xFF;
  data[4] = (addr >> 8) & 0xFF;
  data[5] = CMD_WRITE_RETISTER_3BYTES;
  data[6] = value & 0xFF;
  data[7] = (value >> 8) & 0xFF;
  data[8] = (value >> 16) & 0xFF;
  data[9] = checksum<SSI_UART_WRITE_SEND_PKG_SIZE>(data);

  this->write_array(data);
  this->flush();
  delay(0);
}

bool SY7T609_UART::readRegisterBlocking_(uint16_t addr, uint32_t &value, uint32_t timeout_ms) {
  this->reset_rx_();
  this->uartSendReadCmd(addr);

  const uint32_t started = millis();
  while (millis() - started < timeout_ms) {
    uint8_t byte = 0;
    while (this->rx_len_ < SSI_UART_READ_RECV_PKG_SIZE && this->available() > 0 &&
           this->read_byte(&byte)) {
      if (this->rx_len_ == 0 && byte != REPLY_ACK_WITH_DATA) {
        continue;
      }
      this->rx_buf_[this->rx_len_++] = byte;
    }
    if (this->rx_len_ == SSI_UART_READ_RECV_PKG_SIZE) {
      if (this->frame_checksum_ok_()) {
        value = this->extract_frame_data_();
        this->rx_len_ = 0;
        return true;
      }
      this->resync_frame_();
    }
    delay(1);
    yield();
  }
  ESP_LOGW(TAG, "register 0x%04X blocking read timed out", static_cast<unsigned>(addr));
  this->reset_rx_();
  return false;
}

bool SY7T609_UART::waitCalibrationDone_(uint32_t calibration_mask, uint32_t timeout_ms) {
  const uint32_t started = millis();
  while (millis() - started < timeout_ms) {
    uint32_t command = 0;
    if (this->readRegisterBlocking_(ADDR_COMMAND, command)) {
      // COMMAND 仍带 0xCA 前缀说明校准还在进行中。
      if ((command & CMD_CALIBRATION_PREFIX_MASK) != CMD_CALIBRATION_PREFIX) {
        if ((command & calibration_mask) == 0) {
          return true;
        }
        ESP_LOGE(TAG, "calibration failed, command=0x%06X", static_cast<unsigned>(command));
        return false;
      }
    }
    delay(50);
    yield();
  }
  ESP_LOGE(TAG, "calibration timed out");
  return false;
}

// ============================================================================
// 动作回调队列
// ============================================================================
bool SY7T609_UART::addActionCallBack(ActionCallbackFuncPtr ptrFunc) {
  if (ptrFunc == nullptr) {
    return false;
  }
  if (this->action_count_ >= ACTION_QUEUE_SIZE) {
    ESP_LOGW(TAG, "action queue full, dropping request");
    return false;
  }
  this->action_queue_[this->action_count_++] = ptrFunc;
  return true;
}

void SY7T609_UART::handleActionCallback() {
  if (this->action_count_ == 0) {
    return;
  }
  // 只处理进入本函数时已排队的动作；动作自身新排入的留到下一轮 loop()。
  const uint8_t batch = this->action_count_;
  for (uint8_t i = 0; i < batch; i++) {
    ActionCallbackFuncPtr ptrFunc = this->action_queue_[i];
    if (ptrFunc != nullptr) {
      ESP_LOGI(TAG, "running queued action [%u/%u]", static_cast<unsigned>(i + 1),
               static_cast<unsigned>(batch));
      (this->*ptrFunc)();
    }
  }

  if (this->action_count_ > batch) {
    const uint8_t left = static_cast<uint8_t>(this->action_count_ - batch);
    for (uint8_t i = 0; i < left; i++) {
      this->action_queue_[i] = this->action_queue_[batch + i];
    }
    this->action_count_ = left;
  } else {
    this->action_count_ = 0;
  }

  // 清空可能残留的回复数据，并复位读取状态。
  this->reset_rx_();
  this->m_state = ProcessState::IDLE;
  this->read_index_ = 0;
}

// ============================================================================
// 动作实现
// ============================================================================
void SY7T609_UART::reset_energy_() {
  ESP_LOGI(TAG, "reset energy counters");
  this->uartSendWriteCmd(ADDR_COMMAND, CMD_REG_CLEAR_ENGERGY_COUNTERS);
  delay(SSI_WRITE_SETTLE_MS);
  uint32_t ep_rb = 0;
  if (this->readRegisterBlocking_(ADDR_EPPCNT, ep_rb, 35) && ep_rb > 10u) {
    this->uartSendWriteCmd(ADDR_COMMAND, CMD_REG_CLEAR_ENGERGY_COUNTERS);
    delay(SSI_WRITE_SETTLE_MS);
  }
  // 电量寄存器被清零，强制下一轮立刻重新读取，不受降频周期影响。
  this->invalidate_cached_read_(ADDR_EPPCNT);
}

void SY7T609_UART::reset_calibration_() {
  ESP_LOGI(TAG, "apply fixed calibration");
  // 默认校准表只在按 P11 时用到，放在 flash（PROGMEM）不占 DRAM。
  // 与测量表相同，只能先用 progmem_memcpy 整项拷到栈上再读字段。
  struct CalEntry {
    uint16_t addr;
    uint32_t value;
  };
  static const CalEntry CAL_DEFAULTS[] PROGMEM = {
      {ADDR_IGAIN, DEFAULT_IGAIN},               {ADDR_VGAIN, DEFAULT_VGAIN},
      {ADDR_ISCALE, DEFAULT_ISCALE},             {ADDR_VSCALE, DEFAULT_VSCALE},
      {ADDR_PSCALE, DEFAULT_PSCALE},             {ADDR_ACCUM, DEFAULT_ACCUM},
      {ADDR_IRMS_TARGET, DEFAULT_IRMS_TARGET},   {ADDR_VRMS_TARGET, DEFAULT_VRMS_TARGET},
      {ADDR_POWER_TARGET, DEFAULT_POWER_TARGET}, {ADDR_BUCKETL, DEFAULT_BUCKETL},
      {ADDR_BUCKETH, DEFAULT_BUCKETH},           {ADDR_CONTROL, DEFAULT_CONTROL},
  };
  for (const CalEntry &src : CAL_DEFAULTS) {
    CalEntry e;
    progmem_memcpy(&e, &src, sizeof(e));
    this->uartSendWriteCmd(e.addr, e.value);
    delay(SSI_WRITE_SETTLE_MS);
  }
  this->uartSendWriteCmd(ADDR_COMMAND, CMD_REG_SAVE_TO_FLASH);
  delay(SSI_WRITE_SETTLE_MS);
  ESP_LOGI(TAG, "calibration saved to flash");
}

// 寄存器目标值 = 真实工程量 × 1000，并裁剪到 24bit。
static uint32_t to_target_milli_(float real_value) {
  if (!std::isfinite(real_value)) {
    return 0;
  }
  long v = lroundf(real_value * 1000.0f);
  if (v < 0)
    v = 0;
  return static_cast<uint32_t>(v) & 0xFFFFFFu;
}

void SY7T609_UART::calibrate_voltage_() {
  const uint32_t target = to_target_milli_(this->pending_cal_voltage_);
  // 参考值为 0、负数或 NaN 时换算结果是 0。把 0 写进目标值，芯片会算出接近 0 的增益；
  // 电压读数塌到 0 后会触发欠压保护断开 A1；若随后再按 P18 保存，错误增益还会写进芯片 flash。
  // 所以在写任何寄存器之前直接拒绝。
  if (target == 0) {
    ESP_LOGE(TAG, "calibrate VOLTAGE: invalid reference %.3f V, skipped", this->pending_cal_voltage_);
    return;
  }
  ESP_LOGI(TAG, "calibrate VOLTAGE: real=%.3f V -> VRMS_TARGET=0x%06X", this->pending_cal_voltage_,
           static_cast<unsigned>(target));
  this->uartSendWriteCmd(ADDR_VRMS_TARGET, target);
  delay(SSI_WRITE_SETTLE_MS);
  this->uartSendWriteCmd(ADDR_COMMAND, CMD_REG_CALIBRATION_VOLTAGE);
  delay(SSI_WRITE_SETTLE_MS);
  if (this->waitCalibrationDone_(CMD_REG_CALIBRATION_VOLTAGE & CMD_CALIBRATION_TARGET_MASK)) {
    ESP_LOGI(TAG, "voltage calibration completed; use save_calibration to persist");
  }
}

void SY7T609_UART::calibrate_current_() {
  const uint32_t target = to_target_milli_(this->pending_cal_current_);
  // 原因同 calibrate_voltage_()：写 0 目标值会让芯片算出接近 0 的电流增益，
  // 若随后再按 P18 保存，错误增益还会写进芯片 flash。所以在写任何寄存器之前直接拒绝。
  if (target == 0) {
    ESP_LOGE(TAG, "calibrate CURRENT: invalid reference %.3f A, skipped", this->pending_cal_current_);
    return;
  }
  ESP_LOGI(TAG, "calibrate CURRENT: real=%.3f A -> IRMS_TARGET=0x%06X", this->pending_cal_current_,
           static_cast<unsigned>(target));
  this->uartSendWriteCmd(ADDR_IRMS_TARGET, target);
  delay(SSI_WRITE_SETTLE_MS);
  this->uartSendWriteCmd(ADDR_COMMAND, CMD_REG_CALIBRATION_CURRENT);
  delay(SSI_WRITE_SETTLE_MS);
  if (this->waitCalibrationDone_(CMD_REG_CALIBRATION_CURRENT & CMD_CALIBRATION_TARGET_MASK)) {
    ESP_LOGI(TAG, "current calibration completed; use save_calibration to persist");
  }
}

void SY7T609_UART::calibrate_generic_() {
  ESP_LOGI(TAG, "calibrate GENERIC: reg=0x%04X val=0x%06X cmd=0x%06X",
           static_cast<unsigned>(this->pending_cal_addr_),
           static_cast<unsigned>(this->pending_cal_value_),
           static_cast<unsigned>(this->pending_cal_command_));

  // 先校验命令码再动寄存器：命令不合法时不应留下已改写的目标寄存器。
  if ((this->pending_cal_command_ & CMD_CALIBRATION_PREFIX_MASK) != CMD_CALIBRATION_PREFIX) {
    ESP_LOGE(TAG, "rejected unsafe generic command 0x%06X",
             static_cast<unsigned>(this->pending_cal_command_));
    return;
  }
  if (this->pending_cal_addr_ != ADDR_ERROR) {
    this->uartSendWriteCmd(this->pending_cal_addr_, this->pending_cal_value_);
    delay(SSI_WRITE_SETTLE_MS);
  }
  this->uartSendWriteCmd(ADDR_COMMAND, this->pending_cal_command_);
  delay(SSI_WRITE_SETTLE_MS);
  if (this->waitCalibrationDone_(this->pending_cal_command_ & CMD_CALIBRATION_TARGET_MASK)) {
    ESP_LOGI(TAG, "generic calibration completed; use save_calibration to persist");
  }
}

void SY7T609_UART::save_calibration_() {
  ESP_LOGI(TAG, "save calibration to flash");
  this->uartSendWriteCmd(ADDR_COMMAND, CMD_REG_SAVE_TO_FLASH);
  delay(SSI_WRITE_SETTLE_MS);
}

void SY7T609_UART::configureAlarms_() {
  const auto scaled = [](float value) -> uint32_t {
    if (!std::isfinite(value) || value <= 0.0f)
      return 0;
    return static_cast<uint32_t>(lroundf(value * 1000.0f)) & 0xFFFFFFu;
  };
  const uint32_t hold = std::max<uint32_t>(1u, this->alarm_hold_count_);

  // 阈值只写 RAM，不在每次启动时写 SY7T609 Flash。
  const struct {
    uint16_t addr;
    uint32_t value;
  } ALARM_REGS[] = {
      {ADDR_VMIN_TH, scaled(this->alarm_vmin_)}, {ADDR_VMAX_TH, scaled(this->alarm_vmax_)},
      {ADDR_IMAX_TH, scaled(this->alarm_imax_)}, {ADDR_PMAX_TH, scaled(this->alarm_pmax_)},
      {ADDR_TMAX_TH, scaled(this->alarm_tmax_)}, {ADDR_VMIN_HOLD, hold},
      {ADDR_IMAX_HOLD, hold},                    {ADDR_PMAX_HOLD, hold},
      {ADDR_TMAX_HOLD, hold},                    {ADDR_ALARM_STICKY, ALARM_PROTECTION_MASK},
      {ADDR_ALARM_RESET, ALARM_PROTECTION_MASK},
  };
  for (const auto &entry : ALARM_REGS) {
    this->uartSendWriteCmd(entry.addr, entry.value);
    delay(SSI_WRITE_SETTLE_MS);
  }
  const uint32_t expected_vmax = scaled(this->alarm_vmax_);
  uint32_t sticky_rb = 0;
  uint32_t vmax_rb = 0;
  // Verify BOTH early threshold register (ADDR_VMAX_TH, entry[1]) and tail register (ADDR_ALARM_STICKY, entry[9])
  // so a mid-POR partial wakeup cannot leave VMIN/VMAX thresholds at 0 while marking alarms_configured_ = true.
  const bool vmax_ok = (expected_vmax == 0u) ||
                       (this->readRegisterBlocking_(ADDR_VMAX_TH, vmax_rb, 35) && vmax_rb == expected_vmax);
  const bool sticky_read = this->readRegisterBlocking_(ADDR_ALARM_STICKY, sticky_rb, 35);
  const bool tail_ok = sticky_read &&
                       (((sticky_rb & ALARM_PROTECTION_MASK) == ALARM_PROTECTION_MASK) || (expected_vmax > 0u && vmax_ok));
  if (vmax_ok && tail_ok) {
    this->alarms_configured_ = true;
    ESP_LOGI(TAG, "native alarms configured & verified: %.0f-%.0fV, %.1fA, %.0fW, %.0fC, hold=%u",
             this->alarm_vmin_, this->alarm_vmax_, this->alarm_imax_, this->alarm_pmax_,
             this->alarm_tmax_, static_cast<unsigned>(hold));
  } else {
    this->alarms_configured_ = false;
    ESP_LOGW(TAG, "native alarms write unacknowledged (POR race?); scheduled retry");
  }
  this->reset_rx_();
}

void SY7T609_UART::reset_alarms_() {
  this->uartSendWriteCmd(ADDR_ALARM_RESET, ALARM_PROTECTION_MASK);
  delay(SSI_WRITE_SETTLE_MS);
  ESP_LOGI(TAG, "protection alarms reset");
}

}  // namespace sy7t609
}  // namespace esphome
