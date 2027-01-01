#!/usr/bin/env python3
"""Run ESPHome, streaming network logs from devices whose API key it can't know.

Our configs enable API encryption with no key (`api: encryption:`), because
images are public. Home Assistant sets a key on the device at runtime. From then
on `esphome logs` can't get in: it only knows keys written in the config, so the
device drops it and it retries forever, printing "Successfully connected" each
time.

Every device here also has a web_server, whose event stream carries the same log
lines and needs no key. ESPHome can already read logs from it, but only does so
for configs with no `api:`. This wrapper makes it treat a keyless encrypted API
as unusable for logs. USB logs and everything else are unchanged.

Takes the same arguments as `esphome`. Must run under the Python that has
ESPHome installed; scripts/push.sh takes care of that.
"""
import sys

from esphome import __main__ as cli
from esphome.components.noise import static_encryption_key
from esphome.core import CORE

# ESPHome only consults has_api() to choose how to read logs.
_has_api = cli.has_api


def has_api() -> bool:
    if not _has_api():
        return False
    api = CORE.config["api"] or {}
    keyless = "encryption" in api and static_encryption_key(api) is None
    return not (keyless and cli.has_web_server_logging())


if __name__ == "__main__":
    cli.has_api = has_api
    sys.exit(cli.main())
