import esphome.codegen as cg
import esphome.config_validation as cv
from esphome.components import select, sensor
from esphome.const import (
    CONF_ID,
    CONF_NAME,
    CONF_TIMEOUT,
    ENTITY_CATEGORY_CONFIG,
    ENTITY_CATEGORY_NONE,
)
from esphome.core import CORE, coroutine

from ...mitsubishi_itp import CONF_MITSUBISHI_ITP_ID, MitsubishiUART, mitsubishi_itp_ns
from ..climate import CONF_UART_THERMOSTAT

CONF_TEMPERATURE_SOURCE = (
    "temperature_source"  # This is to create a Select object for selecting a source
)
CONF_SOURCES = "sources"  # This is for specifying additional sources
CONF_ECHO_INTERVAL = "echo_interval"
CONF_RESTORE_ON_BOOT = "restore_on_boot"
CONF_BOOT_BRIDGE_TIMEOUT = "boot_bridge_timeout"
CONF_VANE_POSITION = "vane_position"
CONF_HORIZONTAL_VANE_POSITION = "horizontal_vane_position"

VANE_POSITIONS = ["Auto", "1", "2", "3", "4", "5", "Swing"]
HORIZONTAL_VANE_POSITIONS = ["Auto", "<<", "<", "|", ">", ">>", "<>", "Swing"]

TemperatureSourceSelect = mitsubishi_itp_ns.class_(
    "TemperatureSourceSelect", select.Select
)
VanePositionSelect = mitsubishi_itp_ns.class_("VanePositionSelect", select.Select)
HorizontalVanePositionSelect = mitsubishi_itp_ns.class_(
    "HorizontalVanePositionSelect", select.Select
)


def validate_boot_bridge_timeout(config):
    """The boot bridge is ended by the source timeout logic, so it can't outlast it."""
    if (
        config.get(CONF_RESTORE_ON_BOOT)
        and config[CONF_BOOT_BRIDGE_TIMEOUT] > config[CONF_TIMEOUT]
    ):
        raise cv.Invalid(
            f"{CONF_BOOT_BRIDGE_TIMEOUT} must not be longer than {CONF_TIMEOUT}"
        )
    return config


SELECTS = {
    CONF_TEMPERATURE_SOURCE: (
        select.select_schema(
            TemperatureSourceSelect,
            entity_category=ENTITY_CATEGORY_CONFIG,
            icon="mdi:thermometer-check",
        )
        .extend(
            {
                cv.Optional(CONF_SOURCES, default=[]): cv.ensure_list(
                    cv.use_id(sensor.Sensor)
                ),
                cv.Optional(CONF_TIMEOUT, default="8min"): cv.All(
                    cv.positive_time_period_seconds,
                    cv.Range(
                        min=cv.TimePeriod(seconds=20), max=cv.TimePeriod(minutes=60)
                    ),
                ),
                cv.Optional(CONF_ECHO_INTERVAL, default="0s"): cv.All(
                    cv.positive_time_period_seconds,
                    cv.Any(
                        # TODO: This is silly, but I can't figure out how else to include 0
                        cv.Range(
                            min=cv.TimePeriod(seconds=0),
                            max=cv.TimePeriod(seconds=0),
                        ),
                        cv.Range(
                            min=cv.TimePeriod(seconds=9),
                            max=cv.TimePeriod(minutes=30),
                        ),
                    ),
                ),
                # Persist the last remote temperature sent to the heat pump and re-send it as soon as the heat
                # pump reconnects after a restart, until the selected source reports (or boot_bridge_timeout).
                cv.Optional(CONF_RESTORE_ON_BOOT, default=False): cv.boolean,
                cv.Optional(CONF_BOOT_BRIDGE_TIMEOUT, default="3min"): cv.All(
                    cv.positive_time_period_seconds,
                    cv.Range(
                        min=cv.TimePeriod(seconds=20), max=cv.TimePeriod(minutes=60)
                    ),
                ),
            }
        )
        .add_extra(validate_boot_bridge_timeout),
        [mitsubishi_itp_ns.TEMPERATURE_SOURCE_INTERNAL],
    ),
    CONF_VANE_POSITION: (
        select.select_schema(
            VanePositionSelect,
            entity_category=ENTITY_CATEGORY_NONE,
            icon="mdi:arrow-expand-vertical",
        ),
        VANE_POSITIONS,
    ),
    CONF_HORIZONTAL_VANE_POSITION: (
        select.select_schema(
            HorizontalVanePositionSelect,
            entity_category=ENTITY_CATEGORY_NONE,
            icon="mdi:arrow-expand-horizontal",
        ),
        HORIZONTAL_VANE_POSITIONS,
    ),
}

CONFIG_SCHEMA = cv.Schema(
    {
        cv.GenerateID(CONF_MITSUBISHI_ITP_ID): cv.use_id(MitsubishiUART),
    }
).extend(
    {
        cv.Optional(select_designator): select_schema
        for select_designator, (select_schema, _) in SELECTS.items()
    }
)


def get_sensor_name_from_conf(sensor_id) -> str:
    """Return the configured name for a sensor, or its raw id if no name specified."""
    for entry in CORE.config.get("sensor", []):
        entry_id = entry.get(CONF_ID)
        if entry_id is not None and entry_id.id == sensor_id.id:
            return entry.get(CONF_NAME) or sensor_id.id
    return sensor_id.id


@coroutine
async def to_code(config):
    mitp_component = await cg.get_variable(config[CONF_MITSUBISHI_ITP_ID])

    # Register selects
    for select_designator, (_, select_options) in SELECTS.items():
        sel_opts = list(
            select_options
        )  # Duplicate before append to avoid issues with multiple select definitions
        if select_conf := config.get(select_designator):
            select_component = cg.new_Pvariable(select_conf[CONF_ID])
            cg.add(getattr(mitp_component, "register_listener")(select_component))

            if select_designator == CONF_TEMPERATURE_SOURCE:
                # Check to see if the associated climate has a thermostat defined
                if "climate" in CORE.config:
                    for climate_entry in CORE.config["climate"]:
                        if (
                            isinstance(climate_entry, dict)
                            and CONF_ID in climate_entry
                            and climate_entry.get(CONF_ID)
                            == config[CONF_MITSUBISHI_ITP_ID]
                            and CONF_UART_THERMOSTAT in climate_entry
                        ):
                            # If so, add Thermostat as a temperature source option
                            sel_opts.append(
                                mitsubishi_itp_ns.TEMPERATURE_SOURCE_THERMOSTAT
                            )

                # Add additional configured temperature sensors to the select menu
                for ts_id in select_conf[CONF_SOURCES]:
                    ts = await cg.get_variable(ts_id)
                    ts_name = get_sensor_name_from_conf(ts_id)
                    sel_opts.append(ts_name)
                    # cg.add(
                    #     getattr(select_component, "register_temperature_source")(
                    #         ts.get_name().str()
                    #     )
                    # )
                    cg.add(
                        getattr(ts, "add_on_state_callback")(
                            # TODO: Is there anyway to do this without a raw expression?
                            cg.RawExpression(
                                f"[](float v){{{getattr(mitp_component, 'temperature_source_report')}({cg.safe_exp(ts_name)}, v);}}"
                            )
                        )
                    )
                # If timeout defined
                if sts_conf := select_conf.get(CONF_TIMEOUT):
                    cg.add(
                        getattr(mitp_component, "set_temperature_source_timeout_ms")(
                            cv.positive_time_period_milliseconds(
                                sts_conf
                            ).total_milliseconds
                        )
                    )
                # Restore-on-boot of the last remote temperature
                if select_conf.get(CONF_RESTORE_ON_BOOT):
                    cg.add(
                        getattr(mitp_component, "set_restore_remote_temperature")(True)
                    )
                    cg.add(
                        getattr(mitp_component, "set_boot_bridge_timeout_ms")(
                            cv.positive_time_period_milliseconds(
                                select_conf[CONF_BOOT_BRIDGE_TIMEOUT]
                            ).total_milliseconds
                        )
                    )
                # If echo defined
                if echo_conf := select_conf.get(CONF_ECHO_INTERVAL):
                    cg.add(
                        getattr(mitp_component, "set_temperature_source_echo_ms")(
                            cv.positive_time_period_milliseconds(
                                echo_conf
                            ).total_milliseconds
                        )
                    )

            await cg.register_parented(select_component, mitp_component)

            await select.register_select(
                select_component, select_conf, options=sel_opts
            )
