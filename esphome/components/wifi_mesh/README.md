# `wifi_mesh` (ESP-Mesh-Lite)

Este componente integra ESP-Mesh-Lite como componente externo de ESP-IDF. Toma
el control de la radio Wi-Fi; no declares `wifi:` en el mismo dispositivo.
Funciona en ESP32 original y ESP32-C3 con framework ESP-IDF.

Todo el componente vive en `esphome/components/wifi_mesh`. No necesita otro
repositorio ni código fuera de ESPHome: durante la compilación, el IDF Component
Manager descarga automáticamente `espressif/iot_bridge` 1.0.1 y
`espressif/mesh_lite` 1.0.2.

Configura el mismo `mesh_id`, `channel`, `mesh_ssid` y `mesh_password` en todos
los nodos. El nodo raíz queda limitado al nivel 1 y los hijos bloquean el nivel
1 para no ser elegidos raíz.

```yaml
wifi_mesh:
  role: root
  node_id: central
  mesh_id: 42
  channel: 6
  mesh_ssid: "plant-mesh"
  mesh_password: !secret mesh_password
  remote_sensors:
    - node_id: greenhouse
      key: temperature
      name: "Greenhouse temperature"
      unit_of_measurement: "°C"
      accuracy_decimals: 1
  address_table:
    name: "Mesh child addressing table"
```

En el hijo se declara cada sensor local con un `key` que debe coincidir con la
clave de su entrada en `remote_sensors` del root:

```yaml
wifi_mesh:
  role: child
  node_id: greenhouse
  mesh_id: 42
  channel: 6
  mesh_ssid: "plant-mesh"
  mesh_password: !secret mesh_password
  maximum_level: 2
  local_sensors:
    - sensor: air_temperature
      key: temperature

sensor:
  - platform: dht
    id: air_temperature
    pin: GPIO4
    temperature:
      name: "Local temperature"
    humidity:
      name: "Local humidity"
```

## Opciones

- `role` (obligatorio): `root` o `child`.
- `mesh_id`: 0-255. Se aplica tanto al SDK como a la configuración de Mesh-Lite.
- `channel`: 1-13, por omisión 1.
- `tx_power`: 2-20 dBm, por omisión 8.5. Limitar la potencia y desactivar el
  ahorro de energía evita fallos de autenticación (`AUTH_EXPIRE`) cuando las
  placas están muy cerca.
- `mesh_ssid`: hasta 25 caracteres, porque el SoftAP agrega el sufijo de 7
  caracteres `_xxxxxx` con los últimos bytes de la MAC.
- `mesh_password`: 8-63 caracteres.
- `maximum_level`: nivel máximo permitido, por omisión 5. Un hijo requiere al
  menos 2. Los nodos que alcanzan el nivel máximo actúan como hoja (leaf) y
  Mesh-Lite les apaga el SoftAP, por lo que aparecen en modo STA-only.
- `router`: `{ ssid, password }` opcional para enlazar un nodo con un router
  ascendente.
- `join_without_router`: controla `join_mesh_without_configured_wifi`. Por
  omisión es `true` en un hijo sin `router:` y `false` en el root sin `router:`,
  igual que el ejemplo `no_router` de Espressif. Un hijo sin credenciales de
  router no puede desactivarlo.
- `remote_sensors` y `address_table`: solo en el root.
- `local_sensors`: solo en el hijo.

`node_id` y `key` admiten hasta 23 caracteres ASCII visibles. Declara los
sensores locales normalmente en ESPHome; `local_sensors` selecciona cuáles
publicar por la malla. En la raíz, `remote_sensors` crea entidades ESPHome y
actualiza sus estados al recibir lecturas.

## Funcionamiento

- Las lecturas viajan como mensaje raw de Mesh-Lite con ID `0x45535048` y un
  paquete de 56 bytes: `version` (1), `node_id[24]`, `key[24]`, 3 bytes
  reservados y `value` (`float`, little-endian). El ID de nodo y la clave deben
  terminar en `\0`.
- El callback de recepción valida el paquete y lo encola; el `loop()` de
  ESPHome publica los sensores remotos en el hilo principal.
- La tabla de direcciones se construye en el root con los eventos de nodos de
  Mesh-Lite (`NODE_JOIN`, `NODE_CHANGE`, `NODE_LEAVE`) en lugar de recorrer la
  lista interna sin lock de `esp_mesh_lite_get_nodes_list()`. Muestra nivel, MAC
  e IPv4 de los nodos hijos y solo se publica cuando cambia.
- El componente registra `dump_config()` y un log de estado cada 10 s. En hojas
  STA-only el log indica `SoftAP=disabled` en lugar de mostrar un error.
- Las credenciales no se escriben en los logs del componente; los perfiles STA y
  SoftAP se aplican directamente con `esp_wifi_set_config()`.
