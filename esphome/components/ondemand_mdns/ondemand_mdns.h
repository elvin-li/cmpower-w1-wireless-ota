#pragma once

#include "esphome/core/defines.h"
#include "esphome/core/component.h"
#include "esphome/core/helpers.h"

#if defined(USE_ESP8266) && defined(USE_ARDUINO)
#include <ESP8266mDNS.h>
#if defined(USE_WIFI) && defined(USE_WIFI_IP_STATE_LISTENERS)
#include "esphome/components/network/ip_address.h"
#include "esphome/components/wifi/wifi_component.h"
#define USE_ONDEMAND_MDNS_WIFI_LISTENER
#endif
#endif

namespace esphome::ondemand_mdns {

#if defined(USE_ESP8266) && defined(USE_ARDUINO)
/// Re-entrancy-safe wrapper around LEAmDNSResponder mirroring ESPHome #18760,
/// while suppressing LEAmDNS's internal unremovable netif restart callback so
/// DHCP renewals cannot revive UDP :5353 while mDNS is stopped.
class GuardedMDNSResponder final : public ::esp8266::MDNSImplementation::MDNSResponder {
 public:
  GuardedMDNSResponder() { this->m_bLwipCb = true; }

  bool begin_guarded(const char *hostname) {
    if (!this->_setHostname(hostname)) {
      return false;
    }
    return this->restart_guarded();
  }

  bool restart_guarded() {
    this->in_loop_call_ = true;
    const bool ok = this->_restart();
    this->in_loop_call_ = false;
    if (!ok) {
      return false;
    }
    this->arm_rx_guard_();
    return true;
  }

  void update_guarded() { this->run_guarded_(&GuardedMDNSResponder::update); }
  void close_guarded() { this->run_guarded_(&GuardedMDNSResponder::close); }

 private:
  void arm_rx_guard_() {
    UdpContext *ctx = this->m_pUDPContext;
    if (ctx == nullptr) {
      return;
    }
    ctx->onRx([this]() {
      if (!this->in_loop_call_) {
        this->_callProcess();
      }
    });
  }

  void run_guarded_(bool (GuardedMDNSResponder::*fn)()) {
    UdpContext *ctx = this->m_pUDPContext;
    if (ctx == nullptr) {
      (this->*fn)();
      return;
    }
    this->arm_rx_guard_();
    this->in_loop_call_ = true;
    (this->*fn)();
    while (this->m_pUDPContext != nullptr && this->m_pUDPContext->next()) {
      this->_parseMessage();
    }
    this->in_loop_call_ = false;
  }

  volatile bool in_loop_call_{false};
};
#endif

/// Manages mDNS lifecycle based on Home Assistant / UniHome Native API state
/// subscription liveness: remains completely uninitialized while a state client
/// is connected (or during the boot/restart grace window), starts advertising
/// once disconnected past grace_period_ms, and shuts down again on reconnect.
class OnDemandMDNSComponent final : public Component
#ifdef USE_ONDEMAND_MDNS_WIFI_LISTENER
    ,
                                    public wifi::WiFiIPStateListener
#endif
{
 public:
  static constexpr uint32_t CHECK_INTERVAL_ID = 10;
  static constexpr uint32_t MDNS_POLL_ID = 11;
  static constexpr uint32_t MDNS_POLL_STOP_ID = 12;
  static constexpr uint32_t CHECK_INTERVAL_MS = 1000;
  static constexpr uint32_t MDNS_UPDATE_INTERVAL_MS = 50;
  static constexpr uint32_t MDNS_STEADY_INTERVAL_MS = 1000;
  static constexpr uint32_t MDNS_POLL_WINDOW_MS = 15000;
  static constexpr uint32_t MIN_RESTART_COOLDOWN_MS = 5000;
  static constexpr uint32_t STOP_SETTLE_MS = 15000;

  void setup() override;
  void dump_config() override;
  void on_shutdown() override;
  float get_setup_priority() const override { return setup_priority::AFTER_CONNECTION; }

  void set_grace_period_ms(uint32_t ms) { this->grace_period_ms_ = ms; }
  void set_state_subscription_only(bool v) { this->state_subscription_only_ = v; }
  bool is_advertising() const { return this->mdns_active_; }

#ifdef USE_ONDEMAND_MDNS_WIFI_LISTENER
  void on_ip_state(const network::IPAddresses &ips, const network::IPAddress &dns1,
                   const network::IPAddress &dns2) override;
#endif

 protected:
  bool is_ha_connected_() const;
  bool is_network_ready_() const;
  void check_state_();
  void start_mdns_();
  void stop_mdns_();

#if defined(USE_ESP8266) && defined(USE_ARDUINO)
  void schedule_mdns_poll_(uint32_t interval_ms);
  void start_polling_window_();
  GuardedMDNSResponder mdns_responder_{};
#endif

  uint32_t grace_period_ms_{60000};
  uint32_t disconnected_since_ms_{0};
  uint32_t reconnected_since_ms_{0};
  uint32_t stopped_at_ms_{0};
  bool state_subscription_only_{true};
  bool has_disconnected_since_{false};
  bool has_reconnected_since_{false};
  bool has_stopped_at_{false};
  bool mdns_active_{false};
};

}  // namespace esphome::ondemand_mdns
