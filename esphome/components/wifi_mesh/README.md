# `wifi_mesh` (ESP-Mesh-Lite)

Componente externo de ESPHome que integra ESP-Mesh-Lite sobre ESP-IDF. Toma el
control de la radio Wi-Fi, por lo que **no debes declarar `wifi:`** en el mismo
dispositivo. Está probado en ESP32 original y ESP32-C3 con ESP-IDF 5.5.5.

Todo vive en `esphome/components/wifi_mesh`. No necesita otro repositorio ni
código fuera de ESPHome: durante la compilación, el IDF Component Manager
descarga automáticamente `espressif/iot_bridge` 1.0.1 y
`espressif/mesh_lite` 1.0.2.

## Requisitos

- ESPHome **2026.10.0 o superior** (probado con `2026.10.0-dev`). Usa
  `StringRef` y `cg.slot_counter()` para no reservar memoria dinámica.
- Framework **ESP-IDF** (no Arduino).
- Variantes habilitadas: **ESP32** y **ESP32-C3**. Mesh-Lite 1.0.2 también
  publica librerías para C2, C5, C6, C61, S2 y S3, pero este componente aún no
  las habilita ni las valida en hardware.
- La primera compilación necesita acceso a Internet para descargar los
  componentes de Espressif.

## Instalación como componente externo

### Opción A: desde un repositorio Git

```yaml
external_components:
  - source: github://<usuario>/<repositorio>@<commit-o-tag>
    components: [wifi_mesh]
```

El repositorio debe contener `esphome/components/wifi_mesh` (como este repo) o
`components/wifi_mesh`. Fija siempre un commit o tag en lugar de una rama móvil.
Si el repositorio es un fork completo de ESPHome, el clon es grande; para
distribuirlo es más liviano un repo que solo tenga `components/wifi_mesh`.

### Opción B: copia local

Copia la carpeta `wifi_mesh` dentro de `components/` junto a tu YAML:

```
mi-config/
├── components/
│   └── wifi_mesh/
│       ├── __init__.py
│       ├── wifi_mesh.h
│       └── wifi_mesh.cpp
├── secrets.yaml
├── root.yaml
└── child.yaml
```

```yaml
external_components:
  - source:
      type: local
      path: components
    components: [wifi_mesh]
```

El archivo `test_wifi_mesh.py` solo se usa para ejecutar las pruebas del
desarrollo; no es necesario copiarlo.

## Ejemplo mínimo

Configura el mismo `mesh_id`, `channel`, `mesh_ssid`, `mesh_password` y
`maximum_level` en todos los nodos. El root queda limitado al nivel 1 y los
hijos bloquean el nivel 1 para no ser elegidos root.

### Root

```yaml
esphome:
  name: mesh-root

esp32:
  board: esp32-c3-devkitm-1
  framework:
    type: esp-idf

logger:
api:
ota:
  - platform: esphome

external_components:
  - source:
      type: local
      path: components
    components: [wifi_mesh]

wifi_mesh:
  role: root
  node_id: central
  mesh_id: 42
  channel: 6
  mesh_ssid: "plant-mesh"
  mesh_password: !secret mesh_password
  maximum_level: 2
  remote_sensors:
    - node_id: greenhouse
      key: temperature
      name: "Greenhouse temperature"
      unit_of_measurement: "°C"
      accuracy_decimals: 1
  address_table:
    name: "Mesh child addressing table"
```

### Child

```yaml
esphome:
  name: mesh-child

esp32:
  board: esp32-c3-devkitm-1
  framework:
    type: esp-idf

logger:
api:
ota:
  - platform: esphome

external_components:
  - source:
      type: local
      path: components
    components: [wifi_mesh]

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
  - platform: template
    id: air_temperature
    name: "Local temperature"
    unit_of_measurement: "°C"
    accuracy_decimals: 1
    update_interval: 10s
    lambda: return 21.5f;
```

`secrets.yaml`:

```yaml
mesh_password: "una-clave-de-8-a-63-caracteres"
```

En `examples/` hay copias listas para usar de estos archivos
(`root.yaml`, `child.yaml` y `secrets.yaml.example`). El hijo declara el sensor
normalmente en ESPHome y `local_sensors` selecciona cuáles publicar por la
malla. En la raíz, `remote_sensors` crea las entidades ESPHome y actualiza sus
estados al recibir lecturas.

## Opciones

- `role` (obligatorio): `root` o `child`.
- `node_id` (obligatorio): 1-23 caracteres ASCII `[A-Za-z0-9_.-]`. Debe ser
  único en la malla.
- `mesh_id` (obligatorio): 0-255. Se aplica al SDK y a la configuración de
  Mesh-Lite.
- `channel`: 1-13, por omisión 1.
- `tx_power`: 2-20 dBm, por omisión 8.5. Limitar la potencia y desactivar el
  ahorro de energía evita fallos de autenticación (`AUTH_EXPIRE`) cuando las
  placas están muy cerca. Súbelo si los nodos están lejos.
- `mesh_ssid`: 1-25 caracteres, porque el SoftAP agrega el sufijo de 7
  caracteres `_xxxxxx` con los últimos bytes de la MAC.
- `mesh_password`: 8-63 caracteres.
- `maximum_level`: nivel máximo permitido, por omisión 5. Un hijo requiere al
  menos 2. Los nodos que alcanzan el nivel máximo actúan como hoja (leaf) y
  Mesh-Lite les apaga el SoftAP, por lo que aparecen en modo STA-only. Usa el
  mismo valor en todos los nodos de la malla.
- `router`: `{ ssid, password }` opcional para enlazar el nodo con un router
  ascendente. En una malla con root explícito normalmente se configura solo en
  el root; un root sin `router:` forma la malla sin router.
- `join_without_router`: controla `join_mesh_without_configured_wifi`. Por
  omisión es `true` en un hijo sin `router:` y `false` en el root sin `router:`,
  igual que el ejemplo `no_router` de Espressif. Un valor explícito se respeta,
  salvo que un hijo sin credenciales de router no puede desactivarlo.
- `remote_sensors` y `address_table`: solo en el root.
- `local_sensors`: solo en el hijo.

`node_id` y `key` admiten hasta 23 caracteres ASCII visibles. Deben coincidir
exactamente entre `node_id`/`key` del hijo y `node_id`/`key` de `remote_sensors`
en el root.

## Funcionamiento

- Las lecturas viajan como mensaje raw de Mesh-Lite con ID `0x45535048` y un
  paquete de 56 bytes: `version` (1), `node_id[24]`, `key[24]`, 3 bytes
  reservados y `value` (`float`, little-endian). El ID de nodo y la clave deben
  terminar en `\0`.
- El callback de recepción valida el paquete, rechaza valores no finitos y lo
  encola; el `loop()` de ESPHome publica los sensores remotos en el hilo
  principal. El envío usa `max_retry = 0` para no entregar cada lectura cuatro
  veces.
- La tabla de direcciones se construye en el root con los eventos de nodos de
  Mesh-Lite (`NODE_JOIN`, `NODE_CHANGE`, `NODE_LEAVE`) en lugar de recorrer la
  lista interna sin lock de `esp_mesh_lite_get_nodes_list()`. Muestra nivel, MAC
  e IPv4 de los nodos hijos y solo se publica cuando cambia. Admite hasta 50
  nodos (2048 bytes) y avisa si se trunca.
- El componente registra `dump_config()` y un log de estado cada 10 s. En hojas
  STA-only el log indica `SoftAP=disabled` en lugar de mostrar un error.
- El componente no escribe credenciales en los logs; los perfiles STA y SoftAP
  se aplican directamente con `esp_wifi_set_config()`. Evita subir el nivel de
  log de ESP-IDF en producción y no versiones `secrets.yaml` ni YAML con
  credenciales reales.

## Ajustes globales de ESP-IDF

El componente fija opciones de `sdkconfig` para todo el firmware:

- `CONFIG_MESH_LITE_ENABLE=y`, `CONFIG_MESH_LITE_NODE_INFO_REPORT=y`,
  `CONFIG_MESH_LITE_ID`, `CONFIG_MESH_LITE_MAXIMUM_LEVEL_ALLOWED`,
  `CONFIG_MESH_LITE_REPORT_INTERVAL=10`.
- `CONFIG_LWIP_TCPIP_CORE_LOCKING=n`, `CONFIG_LWIP_CHECK_THREAD_SAFETY=n`,
  `CONFIG_LWIP_DHCPS=y`, `CONFIG_LWIP_DHCPS_MAX_STATION_NUM=8`.
- `CONFIG_ESP_WIFI_ENABLE_WPA3_SAE=n`, `CONFIG_ESP_WIFI_SOFTAP_SAE_SUPPORT=n`,
  `CONFIG_ESP_WIFI_ENABLE_SAE_PK=n`, `CONFIG_ESP_WIFI_ENABLE_SAE_H2E=n`,
  `CONFIG_ESP_WIFI_ENABLE_WPA3_OWE_STA=n` (enlaces solo WPA2-PSK).
- `CONFIG_BRIDGE_ETHERNET_NETIF_ENABLE=n`,
  `CONFIG_BRIDGE_SOFTAP_SSID_END_WITH_THE_MAC=y`.
- `CONFIG_FREERTOS_TIMER_TASK_STACK_DEPTH=4096` y
  `CONFIG_ESP_SYSTEM_EVENT_TASK_STACK_SIZE=4096` para que el core de Mesh-Lite
  no desborde la pila al formatear logs.
- Componentes IDF fijados: `espressif/iot_bridge` 1.0.1 y
  `espressif/mesh_lite` 1.0.2. Si otro componente exige versiones distintas o
  `wifi:`/WPA3, va a haber conflicto.

`CONFLICTS_WITH = ["wifi"]`: cualquier componente que dependa de `wifi` de
ESPHome (por ejemplo `esp32_ble_tracker` con configuración que asuma `wifi`) no
se puede usar en el mismo dispositivo. `logger`, `ota`, `sensor` y
`text_sensor` funcionan.

**Integración con `network`:** el componente se registra en `esphome::network`
mediante `USE_WIFI_MESH`. `network::is_connected()` devuelve `true` cuando la
malla está iniciada y el nodo tiene conectividad: en el root, cuando su STA
obtiene IP del router o, si opera sin router, cuando su SoftAP está activo; en
un hijo, cuando ya está unido a la malla (nivel mayor que 0) y su STA tiene IP.
`network::get_ip_addresses()` devuelve primero la IP STA y luego la del SoftAP
(si está activo y no duplica la STA). Con esto `api:`, `mqtt:`,
`http_request:` y el binary sensor `status` funcionan según el estado real de
la malla; los ejemplos de `examples/` ya incluyen `api:`.

## Solución de problemas

- `esp_wifi_connect[349] return ESP_FAIL:0x300a`: aparece una vez al arrancar
  el root desde el core precompilado de Mesh-Lite; es benigno. Si se repite
  cada 10 s, revisa que el root no tenga `join_without_router: true`.
- `AUTH_EXPIRE` (reason 2) con las placas muy cerca: baja `tx_power` o aléjalas.
  El componente ya fuerza SoftAP WPA2-PSK sin PMF y desactiva power save.
- El child muestra `mode=1` y `SoftAP=disabled`: es una hoja en nivel máximo
  (por ejemplo nivel 2 con `maximum_level: 2`), comportamiento esperado. Si
  necesitas otro nivel, sube `maximum_level` en todos los nodos.
- `Could not send sensor ... ESP_FAIL` en los primeros segundos tras arrancar
  un child: todavía no formó la malla; desaparece al conectarse.
- El root muestra `No child nodes connected` o pierde un nodo: el hijo está
  apagado o fuera de rango; Mesh-Lite expira el nodo a los ~20 s y lo vuelve a
  agregar cuando reconecta.
- El sensor remoto no se actualiza: verifica que `node_id`, `key`, `mesh_id`,
  `channel`, `mesh_ssid` y `mesh_password` coincidan en ambos nodos, y que el
  root esté encendido.
- Logs `NVS: Failed to read IP info from NVS`, `Error Get[4354]` o
  `bridge_wifi: STA Disconnect to the AP`: provienen de ESP-IDF/IoT Bridge y no
  afectan la malla.
- `api` corta la conexión con `Network down; disconnect`, `http_request` falla
  con `Not connected to network` o `mqtt` no conecta: revisa que el nodo haya
  iniciado la malla y tenga IP (`Mesh status` en los logs); estas integraciones
  dependen de `network::is_connected()`. En un hijo, espera a que forme la
  malla (nivel mayor que 0) y obtenga IP; en el root, a que su STA se registre
  en el router o arranque su SoftAP.
- `Mesh node table is full` o `Address table truncated`: hay más nodos que los
  soportados (50 nodos / 2048 bytes de tabla).
- Un hijo con `router:` configurado usa `join_without_router=false` por
  omisión; si quieres que busque la malla sin conectarse al router, configura
  `join_without_router: true` explícitamente o quita `router:`.

## Seguridad

- La malla usa WPA2-PSK con `mesh_password`; los mensajes raw de sensores no
  tienen cifrado ni firma a nivel de aplicación: cualquier nodo con la clave de
  la malla puede inyectar lecturas. Usa una clave y un `mesh_id` únicos, y no
  reutilices la contraseña del router.
- Guarda las credenciales en `secrets.yaml`; no subas `secrets.yaml`, `test.yaml`
  ni YAML con credenciales reales al repositorio.
- El binario y el `sdkconfig` de compilación contienen la contraseña de la malla
  porque el firmware la necesita; no compartas la carpeta de build ni
  `firmware.bin` fuera de tu entorno.

## Pruebas

Con el entorno de desarrollo de ESPHome:

```bash
python -m pytest esphome/components/wifi_mesh/test_wifi_mesh.py tests/unit_tests/components/test_wifi_mesh.py
```

Las pruebas de configuración cubren validaciones de rol, `join_without_router`,
`maximum_level`, `channel`, `tx_power`, longitud de `mesh_ssid` y la generación
de código de `to_code()` (incluidos `router:` y el define `USE_WIFI_MESH`).

En hardware con dos ESP32-C3 (root enlazado al router y child en nivel 2) se
validó que `network::is_connected()` devuelve `true` en ambos nodos,
`http_request:` obtiene HTTP 204 a través de la malla, la API nativa del root
acepta y mantiene la conexión, y las lecturas `MESH_RX` siguen llegando al root.
