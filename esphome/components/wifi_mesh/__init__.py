from pathlib import Path

import esphome.codegen as cg
import esphome.config_validation as cv
from esphome.components import esp32
from esphome.components import sensor
from esphome.components import text_sensor
from esphome.const import CONF_ID, CONF_PASSWORD, CONF_SSID
from esphome.types import ConfigType

DEPENDENCIES = ["esp32"]
AUTO_LOAD = ["network", "sensor", "text_sensor"]
CONFLICTS_WITH = ["wifi"]
wifi_mesh_ns = cg.esphome_ns.namespace("wifi_mesh")
WiFiMesh = wifi_mesh_ns.class_("WiFiMesh", cg.Component)
CONF_ROLE = "role"
CONF_MESH_ID = "mesh_id"
CONF_CHANNEL = "channel"
CONF_TX_POWER = "tx_power"
CONF_NODE_ID = "node_id"
CONF_LOCAL_SENSORS = "local_sensors"
CONF_REMOTE_SENSORS = "remote_sensors"
CONF_ADDRESS_TABLE = "address_table"
CONF_JOIN_WITHOUT_ROUTER = "join_without_router"
CONF_MAXIMUM_LEVEL = "maximum_level"
CONF_ROUTER = "router"
_request_local_sensor_slot = cg.slot_counter("WIFI_MESH_LOCAL_SENSOR_COUNT")
_request_remote_sensor_slot = cg.slot_counter("WIFI_MESH_REMOTE_SENSOR_COUNT")


def _mesh_identifier(value: str) -> str:
    value = cv.string(value)
    if not value or len(value) > 23 or not value.isascii() or not all(
        char.isalnum() or char in "_.-" for char in value
    ):
        raise cv.Invalid("must be 1-23 ASCII letters, digits, dots, underscores, or hyphens")
    return value


_LOCAL_SENSOR_SCHEMA = cv.Schema(
    {
        cv.Required("sensor"): cv.use_id(sensor.Sensor),
        cv.Required("key"): cv.sensitive(_mesh_identifier),
    }
)
_REMOTE_SENSOR_SCHEMA = sensor.sensor_schema().extend(
    {
        cv.Required(CONF_NODE_ID): _mesh_identifier,
        cv.Required("key"): cv.sensitive(_mesh_identifier),
    }
)
_ROUTER_SCHEMA = cv.Schema(
    {
        cv.Required(CONF_SSID): cv.ssid,
        cv.Required(CONF_PASSWORD): cv.sensitive(
            cv.All(cv.string, cv.Any(cv.Length(max=0), cv.Length(min=8, max=63)))
        ),
    }
)
_MESH_OPTIONS_SCHEMA = cv.Schema(
    {
        cv.Required(CONF_ROLE): cv.one_of("root", "child", lower=True),
        cv.Required(CONF_MESH_ID): cv.int_range(min=0, max=255),
        cv.Optional(CONF_CHANNEL, default=1): cv.int_range(min=1, max=13),
        # ESP32-C3 receivers saturate with nearby peers, which makes the join
        # fail with AUTH_EXPIRE. Raise this only for nodes that are far apart.
        cv.Optional(CONF_TX_POWER, default=8.5): cv.float_range(min=2, max=20),
        cv.Required(CONF_NODE_ID): _mesh_identifier,
        # The SoftAP name gets a 7-character "_xxxxxx" MAC suffix appended.
        cv.Required("mesh_ssid"): cv.sensitive(cv.All(cv.ssid, cv.Length(min=1, max=25))),
        cv.Required("mesh_password"): cv.sensitive(cv.All(cv.string, cv.Length(min=8, max=63))),
        cv.Optional(CONF_ROUTER): _ROUTER_SCHEMA,
        cv.Optional(CONF_JOIN_WITHOUT_ROUTER): cv.boolean,
        cv.Optional(CONF_MAXIMUM_LEVEL, default=5): cv.int_range(min=1, max=15),
        cv.Optional(CONF_LOCAL_SENSORS, default=[]): cv.ensure_list(_LOCAL_SENSOR_SCHEMA),
        cv.Optional(CONF_REMOTE_SENSORS, default=[]): cv.ensure_list(_REMOTE_SENSOR_SCHEMA),
        cv.Optional(CONF_ADDRESS_TABLE): text_sensor.text_sensor_schema(),
    }
)

CONFIG_SCHEMA = cv.All(
    cv.Schema({cv.GenerateID(): cv.declare_id(WiFiMesh)})
    .extend(_MESH_OPTIONS_SCHEMA)
    .extend(cv.COMPONENT_SCHEMA),
    cv.only_on_esp32,
    esp32.only_on_variant(supported=[esp32.VARIANT_ESP32, esp32.VARIANT_ESP32C3]),
    cv.only_with_framework("esp-idf"),
)


def _validate_mesh_role(config: ConfigType) -> ConfigType:
    if config[CONF_ROLE] == "child" and config.get(CONF_REMOTE_SENSORS):
        raise cv.Invalid("remote_sensors are only configured on the root")
    if config[CONF_ROLE] == "child" and config.get(CONF_ADDRESS_TABLE):
        raise cv.Invalid("address_table is only configured on the root")
    if config[CONF_ROLE] == "root" and config.get(CONF_LOCAL_SENSORS):
        raise cv.Invalid("local_sensors are only configured on child nodes")
    if config[CONF_ROLE] == "child" and config[CONF_MAXIMUM_LEVEL] < 2:
        raise cv.Invalid("child nodes require maximum_level of at least 2")
    if (
        config[CONF_ROLE] == "child"
        and CONF_ROUTER not in config
        and config.get(CONF_JOIN_WITHOUT_ROUTER) is False
    ):
        raise cv.Invalid(
            "a child without router credentials must join without configured Wi-Fi"
        )
    return config


_MESH_OPTIONS_SCHEMA = cv.All(_MESH_OPTIONS_SCHEMA, _validate_mesh_role)


def _join_without_router(config: ConfigType) -> bool:
    # Matches Espressif's no_router example: children without router credentials
    # join the mesh directly, while the root forms the mesh without attempting
    # to associate with an empty upstream SSID.
    if (join := config.get(CONF_JOIN_WITHOUT_ROUTER)) is not None:
        return join
    return CONF_ROUTER not in config and config[CONF_ROLE] == "child"


async def to_code(config: ConfigType) -> None:
    cg.add_define("USE_WIFI_MESH")
    esp32.add_idf_sdkconfig_option("CONFIG_MESH_LITE_ENABLE", True)
    esp32.add_idf_sdkconfig_option("CONFIG_MESH_LITE_NODE_INFO_REPORT", True)
    esp32.add_idf_sdkconfig_option("CONFIG_MESH_LITE_ID", config[CONF_MESH_ID])
    esp32.add_idf_sdkconfig_option(
        "CONFIG_MESH_LITE_MAXIMUM_LEVEL_ALLOWED", config[CONF_MAXIMUM_LEVEL]
    )
    # The upstream default is five minutes; report often enough for child
    # discovery to be visible during normal operation and commissioning.
    esp32.add_idf_sdkconfig_option("CONFIG_MESH_LITE_REPORT_INTERVAL", 10)
    # Mesh-Lite formats log messages from FreeRTOS timer callbacks. The IDF
    # default (2 KiB) overflows on ESP32-C3 while those callbacks run.
    esp32.add_idf_sdkconfig_option("CONFIG_FREERTOS_TIMER_TASK_STACK_DEPTH", 4096)
    # Mesh-Lite logs floating point values (the "RTC store" line) from the
    # system event task. Newlib's float formatting alone needs more than the
    # IDF default 2 KiB stack and crashes with a stack protection fault.
    esp32.add_idf_sdkconfig_option("CONFIG_ESP_SYSTEM_EVENT_TASK_STACK_SIZE", 4096)
    # Match the ESP-Mesh-Lite example sdkconfig: IoT Bridge uses lwIP timeout
    # APIs during netif setup, which conflict with ESPHome's default core lock.
    esp32.add_idf_sdkconfig_option("CONFIG_LWIP_TCPIP_CORE_LOCKING", False)
    esp32.add_idf_sdkconfig_option("CONFIG_LWIP_CHECK_THREAD_SAFETY", False)
    esp32.add_idf_sdkconfig_option("CONFIG_LWIP_DHCPS", True)
    esp32.add_idf_sdkconfig_option("CONFIG_LWIP_DHCPS_MAX_STATION_NUM", 8)
    esp32.add_idf_sdkconfig_option("CONFIG_BRIDGE_ETHERNET_NETIF_ENABLE", False)
    esp32.add_idf_sdkconfig_option("CONFIG_BRIDGE_SOFTAP_SSID_END_WITH_THE_MAC", True)
    # Keep mesh links on plain WPA2-PSK. Mixed WPA3/SAE support has been
    # associated with ESP32-C3 APSTA peer authentication failures (AUTH_EXPIRE).
    esp32.add_idf_sdkconfig_option("CONFIG_ESP_WIFI_ENABLE_WPA3_SAE", False)
    esp32.add_idf_sdkconfig_option("CONFIG_ESP_WIFI_SOFTAP_SAE_SUPPORT", False)
    esp32.add_idf_sdkconfig_option("CONFIG_ESP_WIFI_ENABLE_SAE_PK", False)
    esp32.add_idf_sdkconfig_option("CONFIG_ESP_WIFI_ENABLE_SAE_H2E", False)
    esp32.add_idf_sdkconfig_option("CONFIG_ESP_WIFI_ENABLE_WPA3_OWE_STA", False)
    # Keep the bridge/Mesh-Lite Kconfig defaults aligned with the configured mesh
    # credentials. The mesh-lite core reads these defaults internally.
    esp32.add_idf_sdkconfig_option("CONFIG_BRIDGE_SOFTAP_SSID", config["mesh_ssid"])
    esp32.add_idf_sdkconfig_option("CONFIG_BRIDGE_SOFTAP_PASSWORD", config["mesh_password"])
    # ESP-IDF 6.1 removed the ESP_IF_WIFI_STA/AP aliases that iot_bridge 1.0.1
    # still passes to esp_wifi_set_config().
    if esp32.idf_version() >= cv.Version(6, 1, 0):
        cg.add_build_flag("-DESP_IF_WIFI_STA=WIFI_IF_STA")
        cg.add_build_flag("-DESP_IF_WIFI_AP=WIFI_IF_AP")
    # ESP-IDF 6.1 removed the built-in json component, but mesh_lite 1.0.2
    # still requires it. Provide the official cJSON replacement under the
    # expected component name so the pinned mesh_lite release keeps working.
    esp32.add_idf_component(name="espressif/cjson", ref="1.7.19~2")
    esp32.add_idf_component(
        name="json",
        path=str(Path(__file__).parent / "idf_components" / "json"),
    )
    # ESP-IDF 6.1 also removed wifi_provisioning, which mesh_lite 1.0.2 lists in
    # REQUIRES even though provisioning stays disabled and its code is not built.
    esp32.add_idf_component(
        name="wifi_provisioning",
        path=str(Path(__file__).parent / "idf_components" / "wifi_provisioning"),
    )
    esp32.add_idf_component(name="espressif/iot_bridge", ref="1.0.1")
    esp32.add_idf_component(name="espressif/mesh_lite", ref="1.0.2")
    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)
    cg.add(var.set_mesh_ssid(config["mesh_ssid"]))
    cg.add(var.set_mesh_password(config["mesh_password"]))
    cg.add(var.set_role(config[CONF_ROLE] == "root"))
    cg.add(var.set_mesh_id(config[CONF_MESH_ID]))
    cg.add(var.set_channel(config[CONF_CHANNEL]))
    cg.add(var.set_tx_power(config[CONF_TX_POWER]))
    cg.add(var.set_node_id(config[CONF_NODE_ID]))
    cg.add(var.set_join_without_router(_join_without_router(config)))
    cg.add(var.set_maximum_level(config[CONF_MAXIMUM_LEVEL]))
    if (router := config.get(CONF_ROUTER)) is not None:
        cg.add(var.set_router_ssid(router[CONF_SSID]))
        cg.add(var.set_router_password(router[CONF_PASSWORD]))
    for local in config[CONF_LOCAL_SENSORS]:
        _request_local_sensor_slot()
        local_sensor = await cg.get_variable(local["sensor"])
        cg.add(var.add_local_sensor(local_sensor, local["key"]))
    for remote in config[CONF_REMOTE_SENSORS]:
        _request_remote_sensor_slot()
        remote_sensor = await sensor.new_sensor(remote)
        cg.add(var.add_remote_sensor(remote_sensor, remote[CONF_NODE_ID], remote["key"]))
    if table_config := config.get(CONF_ADDRESS_TABLE):
        table_sensor = await text_sensor.new_text_sensor(table_config)
        cg.add(var.set_address_table_sensor(table_sensor))
