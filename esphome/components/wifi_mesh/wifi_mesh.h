#pragma once

#include "esphome/core/component.h"
#include "esphome/core/helpers.h"
#include "esphome/core/string_ref.h"
#include "esphome/components/network/ip_address.h"
#include "esphome/components/sensor/sensor.h"
#include "esphome/components/text_sensor/text_sensor.h"

#include <array>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <esp_err.h>
#include <esp_event.h>

namespace esphome::wifi_mesh {

class WiFiMesh : public Component {
 public:
  WiFiMesh();
  static esp_err_t process_sensor_packet(uint8_t *data, uint32_t length, uint8_t **out_data, uint32_t *out_length,
                                         uint32_t sequence);
  void set_mesh_ssid(const char *ssid) { this->mesh_ssid_ = StringRef(ssid); }
  void set_mesh_password(const char *password) { this->mesh_password_ = StringRef(password); }
  void set_router_ssid(const char *ssid) { this->router_ssid_ = StringRef(ssid); }
  void set_router_password(const char *password) { this->router_password_ = StringRef(password); }
  void set_join_without_router(bool join) { this->join_without_router_ = join; }
  void set_maximum_level(uint8_t level) { this->maximum_level_ = level; }
  void set_role(bool root) { this->root_ = root; }
  void set_mesh_id(uint8_t mesh_id) { this->mesh_id_ = mesh_id; }
  void set_channel(uint8_t channel) { this->channel_ = channel; }
  void set_tx_power(float tx_power) { this->tx_power_ = tx_power; }
  void set_node_id(const char *node_id) { this->node_id_ = StringRef(node_id); }
  void set_address_table_sensor(text_sensor::TextSensor *sensor) { this->address_table_sensor_ = sensor; }
#ifdef WIFI_MESH_LOCAL_SENSOR_COUNT
  void add_local_sensor(sensor::Sensor *local_sensor, const char *key) {
    this->local_sensors_.push_back({local_sensor, StringRef(key)});
  }
#endif
#ifdef WIFI_MESH_REMOTE_SENSOR_COUNT
  void add_remote_sensor(sensor::Sensor *remote_sensor, const char *node_id, const char *key) {
    this->remote_sensors_.push_back({remote_sensor, StringRef(node_id), StringRef(key)});
  }
#endif

  void handle_node_event(int32_t event_id, const uint8_t *mac, uint8_t level, uint32_t ip_addr);
  bool is_connected() const;
  network::IPAddresses get_ip_addresses();
  void setup() override;
  void loop() override;
  void dump_config() override;
  float get_setup_priority() const override { return setup_priority::AFTER_WIFI; }

 protected:
  struct MeshNodeEntry {
    uint8_t mac[6]{};
    uint8_t level{0};
    uint32_t ip_addr{0};
    bool used{false};
  };
  // Matches CONFIG_MESH_LITE_MAXIMUM_NODE_NUMBER.
  static constexpr size_t MAX_TRACKED_NODES = 50;
  // Fits the header plus one row per tracked node, including IPv4 addresses.
  static constexpr size_t ADDRESS_TABLE_BUFFER_SIZE = 2048;

  StringRef mesh_ssid_;
  StringRef mesh_password_;
  StringRef router_ssid_;
  StringRef router_password_;
  StringRef node_id_;
  bool join_without_router_{false};
  bool root_{false};
  bool mesh_started_{false};
  uint8_t maximum_level_{5};
  uint8_t mesh_id_{0};
  uint8_t channel_{1};
  float tx_power_{8.5f};
  uint32_t last_mesh_status_log_ms_{0};
  text_sensor::TextSensor *address_table_sensor_{nullptr};
  char last_address_table_[ADDRESS_TABLE_BUFFER_SIZE]{};
  std::array<MeshNodeEntry, MAX_TRACKED_NODES> mesh_nodes_{};
  SemaphoreHandle_t mesh_nodes_mutex_{nullptr};
  esp_event_handler_instance_t mesh_event_instance_{nullptr};
  bool mesh_nodes_overflow_{false};
  char address_table_[ADDRESS_TABLE_BUFFER_SIZE]{};

#ifdef WIFI_MESH_LOCAL_SENSOR_COUNT
  struct LocalSensor {
    sensor::Sensor *sensor;
    StringRef key;
  };
  StaticVector<LocalSensor, WIFI_MESH_LOCAL_SENSOR_COUNT> local_sensors_;
#endif
#ifdef WIFI_MESH_REMOTE_SENSOR_COUNT
  struct RemoteSensor {
    sensor::Sensor *sensor;
    StringRef node_id;
    StringRef key;
  };
  StaticVector<RemoteSensor, WIFI_MESH_REMOTE_SENSOR_COUNT> remote_sensors_;
#endif
  QueueHandle_t received_sensor_queue_{nullptr};
};

extern WiFiMesh *global_wifi_mesh_component;  // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)

}  // namespace esphome::wifi_mesh
