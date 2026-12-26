"""Conditional mDNS component: silent while HA API is subscribed, active after grace timeout."""
from __future__ import annotations

import esphome.codegen as cg
import esphome.config_validation as cv
from esphome.const import CONF_ID
from esphome.core import CORE, coroutine_with_priority
from esphome.coroutine import CoroPriority
import esphome.final_validate as fv
from esphome.types import ConfigType

CODEOWNERS = ["@elvin-li"]
DEPENDENCIES = ["api", "network"]
DOMAIN = "ondemand_mdns"

CONF_GRACE_PERIOD = "grace_period"
CONF_STATE_SUBSCRIPTION_ONLY = "state_subscription_only"

ondemand_mdns_ns = cg.esphome_ns.namespace("ondemand_mdns")
OnDemandMDNSComponent = ondemand_mdns_ns.class_("OnDemandMDNSComponent", cg.Component)


def _consume_mdns_sockets(config: ConfigType) -> ConfigType:
    """Reserve UDP socket capacity matching active IPv4 / IPv6 configuration."""
    from esphome.components import socket

    full_cfg = fv.full_config.get() or {}
    net_cfg = full_cfg.get("network") or {}
    sockets_needed = 2 if net_cfg.get("enable_ipv6", False) else 1
    socket.consume_sockets(sockets_needed, DOMAIN, socket.SocketType.UDP)(config)
    return config


CONFIG_SCHEMA = cv.All(
    cv.Schema(
        {
            cv.GenerateID(): cv.declare_id(OnDemandMDNSComponent),
            cv.Optional(CONF_GRACE_PERIOD, default="60s"): cv.positive_time_period_milliseconds,
            cv.Optional(CONF_STATE_SUBSCRIPTION_ONLY, default=True): cv.boolean,
        }
    ).extend(cv.COMPONENT_SCHEMA),
    cv.only_on(["esp32", "esp8266"]),
)

FINAL_VALIDATE_SCHEMA = cv.Schema(_consume_mdns_sockets)


@coroutine_with_priority(CoroPriority.NETWORK_SERVICES)
async def to_code(config: ConfigType) -> None:
    """Generate C++ initialization for conditional on-demand mDNS."""
    if CORE.is_esp32:
        from esphome.components.esp32 import add_idf_component, add_idf_sdkconfig_option

        add_idf_component(name="espressif/mdns", ref="1.16.1")
        add_idf_sdkconfig_option("CONFIG_MDNS_ENABLE_BROWSE", False)
        add_idf_sdkconfig_option("CONFIG_MDNS_ENABLE_CONSOLE_CLI", False)
        add_idf_sdkconfig_option("CONFIG_MDNS_MAX_INTERFACES", 2)
        add_idf_sdkconfig_option("CONFIG_MDNS_PREDEF_NETIF_STA", True)
        add_idf_sdkconfig_option("CONFIG_MDNS_PREDEF_NETIF_AP", True)
        add_idf_sdkconfig_option("CONFIG_MDNS_PREDEF_NETIF_ETH", False)
        add_idf_sdkconfig_option("CONFIG_MDNS_MAX_SERVICES", 2)
        add_idf_sdkconfig_option("CONFIG_MDNS_ACTION_QUEUE_LEN", 8)
    elif CORE.is_esp8266 and CORE.using_arduino:
        cg.add_library("ESP8266mDNS", None)
        cg.add_build_flag("-DNO_GLOBAL_MDNS")
        if "wifi" in CORE.config:
            from esphome.components import wifi

            wifi.request_wifi_ip_state_listener()

    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)
    cg.add(var.set_grace_period_ms(config[CONF_GRACE_PERIOD]))
    cg.add(var.set_state_subscription_only(config[CONF_STATE_SUBSCRIPTION_ONLY]))
