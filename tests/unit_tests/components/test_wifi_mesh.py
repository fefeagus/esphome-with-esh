"""Configuration and code generation tests for ESP-Mesh-Lite."""

import asyncio
from pathlib import Path
from unittest.mock import AsyncMock, MagicMock, call, patch

import esphome.config_validation as cv
import pytest
from esphome.components import wifi_mesh
from esphome.const import CONF_ID, CONF_PASSWORD, CONF_SSID


def _config(**overrides):
    config = {
        "role": "root",
        "node_id": "central",
        "mesh_id": 42,
        "channel": 6,
        "mesh_ssid": "plant-mesh",
        "mesh_password": "mesh-secret",
        "maximum_level": 6,
        "local_sensors": [],
        "remote_sensors": [],
        CONF_ID: MagicMock(name="wifi_mesh_id"),
    }
    config.update(overrides)
    return config


@pytest.mark.parametrize(
    ("overrides", "expected"),
    [
        ({}, False),
        ({"role": "root", "join_without_router": True}, True),
        ({"role": "child"}, True),
        (
            {
                "role": "child",
                "router": {CONF_SSID: "home", CONF_PASSWORD: "router-secret"},
            },
            False,
        ),
        (
            {
                "role": "child",
                "router": {CONF_SSID: "home", CONF_PASSWORD: "router-secret"},
                "join_without_router": True,
            },
            True,
        ),
    ],
)
def test_join_policy_for_roles(overrides, expected):
    assert wifi_mesh._join_without_router(_config(**overrides)) is expected


@pytest.mark.parametrize(
    "overrides",
    [
        {"role": "invalid"},
        {"mesh_id": 256},
        {"channel": 0},
        {"node_id": "a" * 24},
        {"node_id": "nódo"},
        {"mesh_password": "short"},
        {"maximum_level": 16},
        {"tx_power": 1.5},
        {"tx_power": 20.5},
        {"router": {CONF_SSID: "home", CONF_PASSWORD: "short"}},
        {"role": "child", "join_without_router": False},
        {"role": "child", "remote_sensors": [{"name": "remote"}]},
    ],
)
def test_rejects_invalid_mesh_configuration(overrides):
    with pytest.raises(cv.Invalid):
        wifi_mesh._MESH_OPTIONS_SCHEMA(_config(**overrides))


def test_accepts_router_uplink_and_explicit_join_policy():
    validated = wifi_mesh._MESH_OPTIONS_SCHEMA(
        _config(router={CONF_SSID: "home", CONF_PASSWORD: "router-secret"})
    )
    assert validated["tx_power"] == 8.5
    assert wifi_mesh._join_without_router(validated) is False

    validated = wifi_mesh._MESH_OPTIONS_SCHEMA(_config(join_without_router=False))
    assert wifi_mesh._join_without_router(validated) is False


@pytest.mark.parametrize("role", ["root", "child"])
def test_accepts_root_and_child_roles(role):
    validated = wifi_mesh._MESH_OPTIONS_SCHEMA(_config(role=role))
    assert validated["role"] == role
    assert validated["mesh_id"] == 42
    assert validated["channel"] == 6


def test_local_sensor_key_must_be_stable_ascii():
    with pytest.raises(cv.Invalid):
        wifi_mesh._mesh_identifier("temperatura-é")


def test_to_code_registers_dependencies_and_role_settings():
    config = wifi_mesh._MESH_OPTIONS_SCHEMA(_config())
    config[CONF_ID] = MagicMock(name="wifi_mesh_id")
    mesh_var = MagicMock(name="mesh_var")

    async def run():
        with (
            patch.object(wifi_mesh.cg, "add_define") as add_define,
            patch.object(wifi_mesh.cg, "add_build_flag") as add_build_flag,
            patch.object(wifi_mesh.esp32, "idf_version", return_value=cv.Version(6, 1, 1)),
            patch.object(wifi_mesh.esp32, "add_idf_sdkconfig_option") as sdkconfig,
            patch.object(wifi_mesh.esp32, "add_idf_component") as add_component,
            patch.object(wifi_mesh.cg, "new_Pvariable", return_value=mesh_var) as new_var,
            patch.object(wifi_mesh.cg, "add") as add,
            patch.object(wifi_mesh.cg, "register_component", new_callable=AsyncMock),
        ):
            await wifi_mesh.to_code(config)

        add_define.assert_called_once_with("USE_WIFI_MESH")
        assert add_build_flag.call_args_list == [
            call("-DESP_IF_WIFI_STA=WIFI_IF_STA"),
            call("-DESP_IF_WIFI_AP=WIFI_IF_AP"),
        ]
        assert sdkconfig.call_args_list == [
            call("CONFIG_MESH_LITE_ENABLE", True),
            call("CONFIG_MESH_LITE_NODE_INFO_REPORT", True),
            call("CONFIG_MESH_LITE_ID", 42),
            call("CONFIG_MESH_LITE_MAXIMUM_LEVEL_ALLOWED", 6),
            call("CONFIG_MESH_LITE_REPORT_INTERVAL", 10),
            call("CONFIG_FREERTOS_TIMER_TASK_STACK_DEPTH", 4096),
            call("CONFIG_ESP_SYSTEM_EVENT_TASK_STACK_SIZE", 4096),
            call("CONFIG_LWIP_TCPIP_CORE_LOCKING", False),
            call("CONFIG_LWIP_CHECK_THREAD_SAFETY", False),
            call("CONFIG_LWIP_DHCPS", True),
            call("CONFIG_LWIP_DHCPS_MAX_STATION_NUM", 8),
            call("CONFIG_BRIDGE_ETHERNET_NETIF_ENABLE", False),
            call("CONFIG_BRIDGE_SOFTAP_SSID_END_WITH_THE_MAC", True),
            call("CONFIG_ESP_WIFI_ENABLE_WPA3_SAE", False),
            call("CONFIG_ESP_WIFI_SOFTAP_SAE_SUPPORT", False),
            call("CONFIG_ESP_WIFI_ENABLE_SAE_PK", False),
            call("CONFIG_ESP_WIFI_ENABLE_SAE_H2E", False),
            call("CONFIG_ESP_WIFI_ENABLE_WPA3_OWE_STA", False),
            call("CONFIG_BRIDGE_SOFTAP_SSID", "plant-mesh"),
            call("CONFIG_BRIDGE_SOFTAP_PASSWORD", "mesh-secret"),
        ]
        assert add_component.call_args_list == [
            call(name="espressif/cjson", ref="1.7.19~2"),
            call(
                name="json",
                path=str(Path(wifi_mesh.__file__).parent / "idf_components" / "json"),
            ),
            call(
                name="wifi_provisioning",
                path=str(
                    Path(wifi_mesh.__file__).parent
                    / "idf_components"
                    / "wifi_provisioning"
                ),
            ),
            call(name="espressif/iot_bridge", ref="1.0.1"),
            call(name="espressif/mesh_lite", ref="1.0.2"),
        ]
        new_var.assert_called_once_with(config[CONF_ID])
        assert add.call_args_list == [
            call(mesh_var.set_mesh_ssid("plant-mesh")),
            call(mesh_var.set_mesh_password("mesh-secret")),
            call(mesh_var.set_role(True)),
            call(mesh_var.set_mesh_id(42)),
            call(mesh_var.set_channel(6)),
            call(mesh_var.set_tx_power(8.5)),
            call(mesh_var.set_node_id("central")),
            call(mesh_var.set_join_without_router(False)),
            call(mesh_var.set_maximum_level(6)),
        ]

    asyncio.run(run())


def test_to_code_emits_router_uplink_credentials():
    config = wifi_mesh._MESH_OPTIONS_SCHEMA(
        _config(router={CONF_SSID: "home", CONF_PASSWORD: "router-secret"})
    )
    config[CONF_ID] = MagicMock(name="wifi_mesh_id")
    mesh_var = MagicMock(name="mesh_var")

    async def run():
        with (
            patch.object(wifi_mesh.cg, "add_define"),
            patch.object(wifi_mesh.cg, "add_build_flag"),
            patch.object(wifi_mesh.esp32, "idf_version", return_value=cv.Version(6, 1, 1)),
            patch.object(wifi_mesh.esp32, "add_idf_sdkconfig_option"),
            patch.object(wifi_mesh.esp32, "add_idf_component"),
            patch.object(wifi_mesh.cg, "new_Pvariable", return_value=mesh_var),
            patch.object(wifi_mesh.cg, "add"),
            patch.object(wifi_mesh.cg, "register_component", new_callable=AsyncMock),
        ):
            await wifi_mesh.to_code(config)

        mesh_var.set_join_without_router.assert_called_once_with(False)
        mesh_var.set_router_ssid.assert_called_once_with("home")
        mesh_var.set_router_password.assert_called_once_with("router-secret")

    asyncio.run(run())
