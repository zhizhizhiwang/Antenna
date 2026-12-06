"""Read Antenna's private production settings as data, without shell evaluation."""
from pathlib import Path
import re

PRODUCTION_ORIGIN = "https://mcp.tongji.sh"
DEFAULT_RELAY_ENV = Path(__file__).resolve().parents[1] / ".local/production/relay.env"
_ASSIGNMENT = re.compile(r"^(?:export\s+)?([A-Za-z_][A-Za-z0-9_]*)\s*=(.*)$")
_VALUE = re.compile(r"""(?:'([^']*)'|"([^"]*)"|([^\s'"]*))(?:\s+#.*)?""")


def read_relay_env(path, required):
    """Return only the requested fields; never include credential values in errors."""
    fields = tuple(required)
    wanted = {*fields, "ANTENNA_BASE_URL"}
    values = {}
    try:
        with Path(path).open(encoding="utf-8-sig") as source:
            for line in source:
                assignment = _ASSIGNMENT.fullmatch(line.strip())
                if not assignment or assignment[1] not in wanted:
                    continue
                key, raw = assignment.groups()
                match = _VALUE.fullmatch(raw.strip())
                if not match or key in values:
                    raise ValueError(f"Invalid or duplicate production setting: {key}")
                value = next(part for part in match.groups() if part is not None)
                if not value or not value.isprintable():
                    raise ValueError(f"Empty or invalid production setting: {key}")
                values[key] = value
    except (OSError, UnicodeError) as exc:
        raise ValueError(f"Cannot read production settings at {path}; required: {', '.join(fields)}") from exc
    missing = [key for key in fields if key not in values]
    if missing:
        raise ValueError(f"Missing production settings: {', '.join(missing)}")
    if values.get("ANTENNA_BASE_URL", PRODUCTION_ORIGIN).rstrip("/") != PRODUCTION_ORIGIN:
        raise ValueError("ANTENNA_BASE_URL must match " + PRODUCTION_ORIGIN)
    return {key: values[key] for key in fields}
