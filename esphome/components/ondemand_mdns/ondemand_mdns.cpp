#include "ondemand_mdns.h"

#include "esphome/components/api/api_server.h"
#include "esphome/components/network/util.h"
#include "esphome/core/application.h"
#include "esphome/core/hal.h"
#include "esphome/core/log.h"
#include "esphome/core/version.h"

#ifdef USE_WIFI
#include "esphome/components/wifi/wifi_component.h"
#endif

#ifdef USE_ESP32
#include <mdns.h>
#endif

namespace esphome::ondemand_mdns {

static const char *const TAG = "ondemand_mdns";

#ifndef USE_WEBSERVER_PORT
#define USE_WEBSERVER_PORT 80  // NOLINT
#endif

void OnDemandMDNSComponent::setup() {
#ifdef USE_ONDEMAND_MDNS_WIFI_LISTENER
  if (wifi::global_wifi_component != nullptr) {
    wifi::global_wifi_component->add_ip_state_listener(this);
  }
#endif
  this->set_interval(CHECK_INTERVAL_ID, CHECK_INTERVAL_MS, [this]() { this->check_state_(); });
}

void OnDemandMDNSComponent::dump_config() {
  ESP_LOGCONFIG(TAG, "On-Demand mDNS:");
  ESP_LOGCONFIG(TAG, "  Grace Period: %u ms", static_cast<unsigned>(this->grace_period_ms_));
  ESP_LOGCONFIG(TAG, "  Require State Subscription: %s", YESNO(this->state_subscription_only_));
  ESP_LOGCONFIG(TAG, "  Currently Advertising: %s", YESNO(this->mdns_active_));
}

bool OnDemandMDNSComponent::is_ha_connected_() const {
  return api::global_api_server != nullptr && api::global_api_server->is_connected(this->state_subscription_only_);
}

bool OnDemandMDNSComponent::is_network_ready_() const {
#ifdef USE_WIFI
  auto *wifi = wifi::global_wifi_component;
  return wifi != nullptr && (wifi->is_connected() || wifi->is_ap_active());
#else
  return network::is_connected();
#endif
}

void OnDemandMDNSComponent::check_state_() {
  const uint32_t now = millis();
  if (this->is_ha_connected_()) {
    this->has_disconnected_since_ = false;
    if (this->mdns_active_) {
      if (!this->has_reconnected_since_) {
        this->reconnected_since_ms_ = now;
        this->has_reconnected_since_ = true;
      } else if (static_cast<uint32_t>(now - this->reconnected_since_ms_) >= STOP_SETTLE_MS) {
        this->has_reconnected_since_ = false;
        this->stop_mdns_();
      }
    } else {
      this->has_reconnected_since_ = false;
    }
    return;
  }

  this->has_reconnected_since_ = false;

  if (!this->is_network_ready_()) {
    this->has_disconnected_since_ = false;
    if (this->mdns_active_) {
      this->stop_mdns_();
    }
    return;
  }

  if (!this->has_disconnected_since_) {
    this->disconnected_since_ms_ = now;
    this->has_disconnected_since_ = true;
  }

  if (this->has_stopped_at_ &&
      static_cast<uint32_t>(now - this->stopped_at_ms_) < MIN_RESTART_COOLDOWN_MS) {
    return;
  }

  if (!this->mdns_active_ && static_cast<uint32_t>(now - this->disconnected_since_ms_) >= this->grace_period_ms_) {
    this->start_mdns_();
  }
}

void OnDemandMDNSComponent::start_mdns_() {
  if (this->mdns_active_) {
    return;
  }

  char mac_buf[MAC_ADDRESS_BUFFER_SIZE];
  get_mac_address_into_buffer(mac_buf);
  char cfg_buf[format_hex_size(sizeof(uint32_t))];
  format_hex_to(cfg_buf, App.get_config_hash());

  const uint16_t api_port = api::global_api_server != nullptr ? api::global_api_server->get_port() : 6053;
  const auto &friendly_name = App.get_friendly_name();
  const char *hostname = App.get_name().c_str();

#ifdef USE_ESP32
  esp_err_t err = mdns_init();
  if (err != ESP_OK) {
    ESP_LOGW(TAG, "mdns_init failed: %s", esp_err_to_name(err));
    return;
  }
  err = mdns_hostname_set(hostname);
  if (err != ESP_OK) {
    ESP_LOGW(TAG, "mdns_hostname_set failed: %s", esp_err_to_name(err));
    mdns_free();
    return;
  }
  (void) mdns_instance_name_set(hostname);

  mdns_txt_item_t txt_items[7];
  size_t n = 0;
  if (!friendly_name.empty()) {
    txt_items[n++] = {"friendly_name", friendly_name.c_str()};
  }
  txt_items[n++] = {"version", ESPHOME_VERSION};
  txt_items[n++] = {"config_hash", cfg_buf};
  txt_items[n++] = {"mac", mac_buf};
  txt_items[n++] = {"platform", "ESP32"};
  txt_items[n++] = {"board", ESPHOME_BOARD};
  txt_items[n++] = {"network", "wifi"};

  err = mdns_service_add(nullptr, "_esphomelib", "_tcp", api_port, txt_items, n);
  if (err != ESP_OK) {
    ESP_LOGW(TAG, "Failed to register _esphomelib: %s", esp_err_to_name(err));
    mdns_free();
    return;
  }
#ifdef USE_WEBSERVER
  err = mdns_service_add(nullptr, "_http", "_tcp", USE_WEBSERVER_PORT, nullptr, 0);
  if (err != ESP_OK) {
    ESP_LOGW(TAG, "Failed to register _http: %s", esp_err_to_name(err));
  }
#endif
  this->mdns_active_ = true;
  ESP_LOGI(TAG, "Started on-demand mDNS after API disconnect");
#elif defined(USE_ESP8266) && defined(USE_ARDUINO)
  if (!this->mdns_responder_.begin_guarded(hostname)) {
    ESP_LOGW(TAG, "LEAmDNS begin_guarded failed");
    return;
  }

  auto svc = this->mdns_responder_.addService(nullptr, "esphomelib", "tcp", api_port);
  if (svc == nullptr) {
    ESP_LOGW(TAG, "LEAmDNS addService(_esphomelib._tcp) failed");
    this->mdns_responder_.close_guarded();
    return;
  }
  if (!friendly_name.empty()) {
    this->mdns_responder_.addServiceTxt(svc, "friendly_name", friendly_name.c_str());
  }
  this->mdns_responder_.addServiceTxt(svc, "version", ESPHOME_VERSION);
  this->mdns_responder_.addServiceTxt(svc, "config_hash", cfg_buf);
  this->mdns_responder_.addServiceTxt(svc, "mac", mac_buf);
  this->mdns_responder_.addServiceTxt(svc, "platform", "ESP8266");
  this->mdns_responder_.addServiceTxt(svc, "board", ESPHOME_BOARD);
  this->mdns_responder_.addServiceTxt(svc, "network", "wifi");
#ifdef USE_WEBSERVER
  this->mdns_responder_.addService(nullptr, "http", "tcp", USE_WEBSERVER_PORT);
#endif
  this->mdns_active_ = true;
  this->mdns_responder_.update_guarded();
  this->start_polling_window_();
  ESP_LOGI(TAG, "Started on-demand mDNS after API disconnect");
#endif
}

void OnDemandMDNSComponent::stop_mdns_() {
  if (!this->mdns_active_) {
    return;
  }
#ifdef USE_ESP32
  mdns_service_remove_all();
  mdns_free();
#elif defined(USE_ESP8266) && defined(USE_ARDUINO)
  this->cancel_interval(MDNS_POLL_ID);
  this->cancel_timeout(MDNS_POLL_STOP_ID);
  this->mdns_responder_.close_guarded();
#endif
  this->mdns_active_ = false;
  this->stopped_at_ms_ = millis();
  this->has_stopped_at_ = true;
  ESP_LOGI(TAG, "Stopped on-demand mDNS after API reconnect");
}

#if defined(USE_ESP8266) && defined(USE_ARDUINO)
void OnDemandMDNSComponent::schedule_mdns_poll_(uint32_t interval_ms) {
  this->set_interval(MDNS_POLL_ID, interval_ms, [this]() {
    if (!this->mdns_active_) {
      return;
    }
#ifdef USE_ONDEMAND_MDNS_WIFI_LISTENER
    auto *wifi = wifi::global_wifi_component;
    if (wifi != nullptr && (wifi->is_roaming() || (!wifi->is_connected() && !wifi->is_ap_active()))) {
      return;
    }
#endif
    this->mdns_responder_.update_guarded();
  });
}

void OnDemandMDNSComponent::start_polling_window_() {
  // Fast 50ms burst for initial RFC 6762 startup probes & announcements, then relax to 1s TTL maintenance
  this->schedule_mdns_poll_(MDNS_UPDATE_INTERVAL_MS);
  this->set_timeout(MDNS_POLL_STOP_ID, MDNS_POLL_WINDOW_MS, [this]() {
    if (this->mdns_active_) {
      this->schedule_mdns_poll_(MDNS_STEADY_INTERVAL_MS);
    } else {
      this->cancel_interval(MDNS_POLL_ID);
    }
  });
}
#endif

#ifdef USE_ONDEMAND_MDNS_WIFI_LISTENER
void OnDemandMDNSComponent::on_ip_state(const network::IPAddresses &ips, const network::IPAddress &,
                                        const network::IPAddress &) {
  if (this->mdns_active_ && ips[0].is_set()) {
    if (this->mdns_responder_.restart_guarded()) {
      this->mdns_responder_.update_guarded();
      this->start_polling_window_();
    }
  }
}
#endif

void OnDemandMDNSComponent::on_shutdown() { this->stop_mdns_(); }

}  // namespace esphome::ondemand_mdns
