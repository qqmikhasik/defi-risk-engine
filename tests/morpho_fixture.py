"""Только тестовые сценарии с заранее заданными событиями Morpho используют этот транспорт."""
import os
from pathlib import Path


def environment(source, flag=None, recording=False):
    settings = dict(os.environ, DRE_FIXTURE_SOURCE=str(Path(source).resolve()))
    if flag:
        settings["DRE_FIXTURE_FLAG"] = flag
    if recording:
        settings["DRE_FIXTURE_RECORD"] = "1"
    return settings


def fixture_binary(product):
    return Path(product).resolve().parent / "tests" / "morpho_fixture_cli"
