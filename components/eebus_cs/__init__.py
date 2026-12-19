"""ESPHome external component: eebus_cs

EEBus SHIP/SPINE LPC CS (Controllable System) actor for §14a EnWG.

Pairing flow:
  1. First boot: certificate generated, local SKI shown in web UI.
  2. CLS-Steuerbox connects → pending SKI appears in web UI.
  3. User presses "Pairing akzeptieren" button in web UI.
  4. SKI persisted to NVS — survives reboot.
  5. LPC limits received → on_limit_active trigger fires.
"""

import os
import esphome.codegen as cg
import esphome.config_validation as cv
from esphome import automation
from esphome.components import socket, text_sensor
from esphome.const import CONF_ID, CONF_TRIGGER_ID

DEPENDENCIES = ["network", "esp32", "text_sensor"]
CODEOWNERS   = ["@bgewehr"]
MULTI_CONF   = False

eebus_cs_ns        = cg.esphome_ns.namespace("eebus_cs")
EebusCsComponent   = eebus_cs_ns.class_("EebusCsComponent", cg.Component)

LimitActiveTrigger   = eebus_cs_ns.class_("LimitActiveTrigger",   automation.Trigger.template(cg.float_))
LimitClearedTrigger  = eebus_cs_ns.class_("LimitClearedTrigger",  automation.Trigger.template())
PairingRequestTrigger= eebus_cs_ns.class_("PairingRequestTrigger", automation.Trigger.template(cg.std_string))

AcceptPairingAction = eebus_cs_ns.class_("AcceptPairingAction", automation.Action)
RejectPairingAction = eebus_cs_ns.class_("RejectPairingAction", automation.Action)

CONF_REMOTE_SKI         = "remote_ski"
CONF_SHIP_PORT          = "ship_port"
CONF_DEVICE_BRAND       = "device_brand"
CONF_DEVICE_TYPE        = "device_type"
CONF_DEVICE_MODEL       = "device_model"
CONF_FAILSAFE_LIMIT     = "failsafe_limit_w"
CONF_ON_LIMIT_ACTIVE    = "on_limit_active"
CONF_ON_LIMIT_CLEARED   = "on_limit_cleared"
CONF_ON_PAIRING_REQUEST = "on_pairing_request"
CONF_ACTIVE_USE_CASES_TEXT_SENSOR = "active_use_cases_text_sensor"
CONF_SUPPORTED_USE_CASES_TEXT_SENSOR = "supported_use_cases_text_sensor"

def _consume_eebus_cs_sockets(config):
    # httpd_ssl instance: 1 HTTPS listen + 2 active WS connections + 1 ctrl_port = 4 sockets
    socket.consume_sockets(1, "eebus_cs", socket.SocketType.TCP_LISTEN)(config)
    socket.consume_sockets(3, "eebus_cs")(config)
    return config


CONFIG_SCHEMA = cv.All(
    cv.Schema({
        cv.GenerateID(): cv.declare_id(EebusCsComponent),
        cv.Optional(CONF_SHIP_PORT,      default=4712):          cv.port,
        cv.Optional(CONF_REMOTE_SKI,     default=""):            cv.string,
        cv.Optional(CONF_DEVICE_BRAND,   default="DIY"):         cv.string_strict,
        cv.Optional(CONF_DEVICE_TYPE,    default="HEMS"):        cv.string_strict,
        cv.Optional(CONF_DEVICE_MODEL,   default="ESP32-HEMS-14a"): cv.string_strict,
        cv.Optional(CONF_FAILSAFE_LIMIT, default=4200.0):        cv.positive_float,
        cv.Optional(CONF_ACTIVE_USE_CASES_TEXT_SENSOR): cv.use_id(text_sensor.TextSensor),
        cv.Optional(CONF_SUPPORTED_USE_CASES_TEXT_SENSOR): cv.use_id(text_sensor.TextSensor),
        cv.Optional(CONF_ON_LIMIT_ACTIVE): automation.validate_automation({
            cv.GenerateID(CONF_TRIGGER_ID): cv.declare_id(LimitActiveTrigger),
        }),
        cv.Optional(CONF_ON_LIMIT_CLEARED): automation.validate_automation({
            cv.GenerateID(CONF_TRIGGER_ID): cv.declare_id(LimitClearedTrigger),
        }),
        cv.Optional(CONF_ON_PAIRING_REQUEST): automation.validate_automation({
            cv.GenerateID(CONF_TRIGGER_ID): cv.declare_id(PairingRequestTrigger),
        }),
    }).extend(cv.COMPONENT_SCHEMA),
    _consume_eebus_cs_sockets,
)


def _generate_unity_build(component_dir, repo_root):
    """Generate per-source wrapper .c files for the openeebus library.

    Each wrapper includes exactly one openeebus C source file, so every
    openeebus source compiles as its own translation unit. This avoids
    symbol collisions that occur with a single-file unity build (the
    openeebus code uses file-scoped static function names that collide
    across translation units).

    All wrappers are placed in component_dir alongside this __init__.py.
    ESPHome's ComponentManifest scans that directory for .c files and
    copies them to build/src/esphome/components/eebus_cs/.
    The generated src/CMakeLists.txt uses GLOB_RECURSE, so they are
    compiled automatically.

    Include paths are relative to the -I search roots:
      -I repo_root/openeebus/  ->  #include "src/common/foo.c"
    """
    openeebus_src = os.path.join(repo_root, "openeebus", "src")

    EXCLUDE = {
        "debug.c",                  # libwebsockets → replaced inline (see below)
        "tls_certificate.c",        # OpenSSL      → _mbedtls.c used
        "eebus_mutex.c",            # pthread       → _freertos.c used
        "eebus_thread.c",           # pthread       → _freertos.c used
        "eebus_queue.c",            # pthread       → _freertos.c used
        "ship_mdns.c",              # abstraction used only by optional lwIP backend
        "http_server_native.c",
        "websocket_server_native.c",
        "websocket_server_creator_native.c",
    }
    EXCLUDE_PATTERNS = (
        "eebus_timer_linux", "eebus_timer_windows", "eebus_timer_apple",
        "eebus_socket_posix", "eebus_socket_winsock",
        "ship_mdns_impl_lwip", "mdns_dns_",
        "openssl_util", "applink", "_avahi", "_bonjour", "eebus_cli",
    )

    def should_exclude(root, fname):
        normalized_root = os.path.relpath(root, openeebus_src).replace("\\", "/")
        return (
            normalized_root in ("ship/websocket/lws", "ship/websocket/native/tls/openssl")
            or fname in EXCLUDE
            or any(p in fname for p in EXCLUDE_PATTERNS)
        )

    # Remove previously generated wrapper files (prefix oe__)
    for f in os.listdir(component_dir):
        if f.startswith("oe__") and f.endswith(".c"):
            os.remove(os.path.join(component_dir, f))

    written = []

    # debug.c replacement — single wrapper with inline ESP32 implementation
    debug_path = os.path.join(component_dir, "oe__debug_esp32.c")
    with open(debug_path, "w", encoding="utf-8") as fh:
        fh.write(
            "// ESP32 replacement for openeebus src/common/debug.c\n"
            "// (original requires libwebsockets)\n"
            "#include <stdarg.h>\n"
            "#include <stddef.h>\n"
            '#include "esp_log.h"\n'
            "#define EEBUS_PLATFORM_FREERTOS 1\n"
            "#define EEBUS_PLATFORM_ESP32    1\n"
            'static const char *EEBUS_DBG_TAG_ = "openeebus";\n'
            "void DebugPrintf(const char *format, ...) {\n"
            "  va_list args; va_start(args, format);\n"
            "  esp_log_writev(ESP_LOG_DEBUG, EEBUS_DBG_TAG_, format, args);\n"
            "  va_end(args);\n"
            "}\n"
            "void DebugHexdump(void *data, size_t data_size) {\n"
            "  ESP_LOG_BUFFER_HEXDUMP(EEBUS_DBG_TAG_, data, data_size, ESP_LOG_DEBUG);\n"
            "}\n"
        )
    written.append("oe__debug_esp32.c")

    # One wrapper per openeebus C source
    for root, _, files in os.walk(openeebus_src):
        for fname in sorted(files):
            if not fname.endswith(".c") or should_exclude(root, fname):
                continue
            src_path = os.path.join(root, fname)
            rel = os.path.relpath(src_path, os.path.join(repo_root, "openeebus")).replace("\\", "/")
            # Unique filename: flatten path, prefix oe__
            safe_name = "oe__" + rel.replace("/", "__").replace(".", "_") + ".c"
            wrapper = os.path.join(component_dir, safe_name)
            with open(wrapper, "w", encoding="utf-8") as fh:
                fh.write(
                    f"// openeebus wrapper: {rel}\n"
                    "#define EEBUS_PLATFORM_FREERTOS 1\n"
                    "#define EEBUS_PLATFORM_ESP32    1\n"
                    f'#include "{rel}"\n'
                )
            written.append(safe_name)

    for fname in ("http_server_esp32.c", "websocket_server_esp32.c"):
        rel = f"port/esp32/websocket/{fname}"
        safe_name = "oe__" + rel.replace("/", "__").replace(".", "_") + ".c"
        with open(os.path.join(component_dir, safe_name), "w", encoding="utf-8") as wrapper:
            wrapper.write(f'#include "{rel}"\n')
        written.append(safe_name)
    return written


async def to_code(config):
    component_dir = os.path.dirname(os.path.abspath(__file__))
    repo_root     = os.path.dirname(os.path.dirname(component_dir))

    # Generate per-source wrapper .c files (oe__*.c) in this directory.
    # Each wrapper includes exactly one openeebus C source so they compile
    # as separate translation units — avoids symbol collisions in unity builds.
    # Runs before ESPHome copies source files to build/src/.
    _generate_unity_build(component_dir, repo_root)

    # Add include search paths (forward slashes — required by Xtensa GCC on Windows).
    for path in (repo_root, os.path.join(repo_root, "openeebus")):
        cg.add_build_flag("-I" + path.replace("\\", "/"))

    cg.add_build_flag(r'-DMBEDTLS_CONFIG_FILE=\"mbedtls/esp_config.h\"')
    cg.add_build_flag("-DEEBUS_NATIVE_SOCKET_LWIP=1")
    cg.add_build_flag("-DEEBUS_NATIVE_WS_CLIENT_STACK_SIZE=12288")
    cg.add_build_flag("-DEEBUS_SHIP_NODE_STACK_SIZE=6144")
    from esphome.components.esp32 import add_idf_sdkconfig_option, include_builtin_idf_component
    include_builtin_idf_component("esp_https_server")
    add_idf_sdkconfig_option("CONFIG_ESP_HTTPS_SERVER_ENABLE", True)
    add_idf_sdkconfig_option("CONFIG_HTTPD_WS_SUPPORT", True)
    add_idf_sdkconfig_option("CONFIG_LWIP_DNS_SUPPORT_MDNS_QUERIES", True)
    add_idf_sdkconfig_option("CONFIG_MDNS_MULTIPLE_INSTANCE", True)

    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)
    cg.add(var.set_ship_port(config[CONF_SHIP_PORT]))
    cg.add(var.set_remote_ski(config[CONF_REMOTE_SKI]))
    cg.add(var.set_device_brand(config[CONF_DEVICE_BRAND]))
    cg.add(var.set_device_type(config[CONF_DEVICE_TYPE]))
    cg.add(var.set_device_model(config[CONF_DEVICE_MODEL]))
    cg.add(var.set_failsafe_limit_w(config[CONF_FAILSAFE_LIMIT]))

    if CONF_ACTIVE_USE_CASES_TEXT_SENSOR in config:
        active_use_cases_sensor = await cg.get_variable(config[CONF_ACTIVE_USE_CASES_TEXT_SENSOR])
        cg.add(var.set_active_use_cases_text_sensor(active_use_cases_sensor))

    if CONF_SUPPORTED_USE_CASES_TEXT_SENSOR in config:
        supported_use_cases_sensor = await cg.get_variable(config[CONF_SUPPORTED_USE_CASES_TEXT_SENSOR])
        cg.add(var.set_supported_use_cases_text_sensor(supported_use_cases_sensor))

    for conf in config.get(CONF_ON_LIMIT_ACTIVE, []):
        trigger = cg.new_Pvariable(conf[CONF_TRIGGER_ID], var)
        await automation.build_automation(trigger, [(cg.float_, "x")], conf)

    for conf in config.get(CONF_ON_LIMIT_CLEARED, []):
        trigger = cg.new_Pvariable(conf[CONF_TRIGGER_ID], var)
        await automation.build_automation(trigger, [], conf)

    for conf in config.get(CONF_ON_PAIRING_REQUEST, []):
        trigger = cg.new_Pvariable(conf[CONF_TRIGGER_ID], var)
        await automation.build_automation(trigger, [(cg.std_string, "x")], conf)
