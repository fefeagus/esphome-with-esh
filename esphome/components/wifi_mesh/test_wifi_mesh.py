"""Focused validation checks for the ESP-Mesh-Lite YAML options."""

import unittest

import esphome.config_validation as cv
from esphome.components.wifi_mesh import _MESH_OPTIONS_SCHEMA, _join_without_router
from esphome.types import ConfigType


def _config(**overrides) -> ConfigType:
    config: ConfigType = {
        "role": "root",
        "node_id": "central",
        "mesh_id": 42,
        "channel": 6,
        "mesh_ssid": "plant-mesh",
        "mesh_password": "mesh-secret",
    }
    config.update(overrides)
    return config


class WiFiMeshConfigTest(unittest.TestCase):
    def test_root_starts_mesh_without_router_credentials(self) -> None:
        validated = _MESH_OPTIONS_SCHEMA(_config())
        self.assertFalse(_join_without_router(validated))

    def test_child_without_router_searches_for_mesh_root(self) -> None:
        validated = _MESH_OPTIONS_SCHEMA(_config(role="child"))
        self.assertTrue(_join_without_router(validated))

    def test_explicit_join_without_router_overrides_default(self) -> None:
        validated = _MESH_OPTIONS_SCHEMA(_config(join_without_router=True))
        self.assertTrue(_join_without_router(validated))

    def test_child_without_router_cannot_disable_join_without_router(self) -> None:
        with self.assertRaises(cv.Invalid):
            _MESH_OPTIONS_SCHEMA(
                _config(role="child", join_without_router=False)
            )

    def test_child_may_use_a_router_uplink(self) -> None:
        validated = _MESH_OPTIONS_SCHEMA(
            _config(role="child", router={"ssid": "home", "password": "router-secret"})
        )
        self.assertFalse(_join_without_router(validated))

    def test_root_may_connect_to_router(self) -> None:
        validated = _MESH_OPTIONS_SCHEMA(
            _config(router={"ssid": "home", "password": "router-secret"})
        )
        self.assertFalse(_join_without_router(validated))

    def test_child_rejects_address_table(self) -> None:
        with self.assertRaises(cv.Invalid):
            _MESH_OPTIONS_SCHEMA(
                _config(role="child", address_table={"name": "Mesh nodes"})
            )

    def test_child_rejects_root_remote_sensor_configuration(self) -> None:
        with self.assertRaises(cv.Invalid):
            _MESH_OPTIONS_SCHEMA(_config(role="child", remote_sensors=[{}]))

    def test_root_rejects_local_sensor_configuration(self) -> None:
        with self.assertRaises(cv.Invalid):
            _MESH_OPTIONS_SCHEMA(
                _config(local_sensors=[{"sensor": "air_temperature", "key": "temp"}])
            )

    def test_child_requires_maximum_level_at_least_two(self) -> None:
        with self.assertRaises(cv.Invalid):
            _MESH_OPTIONS_SCHEMA(_config(role="child", maximum_level=1))

    def test_channel_zero_is_rejected(self) -> None:
        with self.assertRaises(cv.Invalid):
            _MESH_OPTIONS_SCHEMA(_config(channel=0))

    def test_mesh_ssid_must_leave_room_for_mac_suffix(self) -> None:
        _MESH_OPTIONS_SCHEMA(_config(mesh_ssid="a" * 25))
        with self.assertRaises(cv.Invalid):
            _MESH_OPTIONS_SCHEMA(_config(mesh_ssid="a" * 26))


if __name__ == "__main__":
    unittest.main()
