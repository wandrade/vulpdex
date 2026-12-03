import esphome.codegen as cg
import esphome.config_validation as cv
from esphome import automation
from esphome.components import spi
from esphome.const import CONF_ID, CONF_TRIGGER_ID

CODEOWNERS = ["@jukeslot"]
DEPENDENCIES = ["spi"]

pn532_multi_ns = cg.esphome_ns.namespace("pn532_multi")
PN532Multi = pn532_multi_ns.class_(
    "PN532Multi", cg.PollingComponent, spi.SPIDevice
)
TagTrigger = pn532_multi_ns.class_(
    "TagTrigger",
    automation.Trigger.template(cg.std_string, cg.std_string, cg.float_),
)

CONF_ON_TAGS = "on_tags"

CONFIG_SCHEMA = cv.Schema(
    {
        cv.GenerateID(): cv.declare_id(PN532Multi),
        cv.Optional(CONF_ON_TAGS): automation.validate_automation(
            {cv.GenerateID(CONF_TRIGGER_ID): cv.declare_id(TagTrigger)}
        ),
    }
).extend(spi.spi_device_schema(cs_pin_required=True)).extend(
    cv.polling_component_schema("200ms")
)


async def to_code(config):
    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)
    await spi.register_spi_device(var, config)
    for conf in config.get(CONF_ON_TAGS, []):
        trigger = cg.new_Pvariable(conf[CONF_TRIGGER_ID], var)
        await automation.build_automation(
            trigger,
            [
                (cg.std_string, "tag1"),
                (cg.std_string, "tag2"),
                (cg.float_, "poll_ms"),
            ],
            conf,
        )
