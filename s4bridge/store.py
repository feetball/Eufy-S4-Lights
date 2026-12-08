"""Scenes, schedules and settings, kept in one JSON file."""
from __future__ import annotations

import json
import os
import tempfile
import uuid
from pathlib import Path

DEFAULTS = {
    "scenes": [],
    "schedules": [],
    # target: controller picked on the Bluetooth tab ({"name", "address"});
    # None means use --name/--address (S4_NAME/S4_ADDRESS).
    "settings": {"latitude": None, "longitude": None, "palette_limit": 50, "target": None},
}


class Store:
    def __init__(self, path: Path) -> None:
        self.path = Path(path)
        self.data = json.loads(json.dumps(DEFAULTS))
        if self.path.exists():
            loaded = json.loads(self.path.read_text(encoding="utf-8"))
            for key in DEFAULTS:
                if key in loaded:
                    if isinstance(DEFAULTS[key], dict):
                        self.data[key].update(loaded[key])
                    else:
                        self.data[key] = loaded[key]

    def save(self) -> None:
        self.path.parent.mkdir(parents=True, exist_ok=True)
        fd, tmp = tempfile.mkstemp(dir=self.path.parent, suffix=".tmp")
        with os.fdopen(fd, "w", encoding="utf-8") as handle:
            json.dump(self.data, handle, indent=1)
        os.replace(tmp, self.path)

    # generic list helpers ------------------------------------------------
    def items(self, kind: str) -> list[dict]:
        return self.data[kind]

    def get(self, kind: str, item_id: str) -> dict | None:
        return next((item for item in self.data[kind] if item["id"] == item_id), None)

    def add(self, kind: str, item: dict) -> dict:
        item = {**item, "id": uuid.uuid4().hex[:10]}
        self.data[kind].append(item)
        self.save()
        return item

    def replace(self, kind: str, item_id: str, item: dict) -> dict | None:
        for index, existing in enumerate(self.data[kind]):
            if existing["id"] == item_id:
                self.data[kind][index] = {**item, "id": item_id}
                self.save()
                return self.data[kind][index]
        return None

    def remove(self, kind: str, item_id: str) -> bool:
        before = len(self.data[kind])
        self.data[kind] = [item for item in self.data[kind] if item["id"] != item_id]
        self.save()
        return len(self.data[kind]) != before
