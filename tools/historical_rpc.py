"""FR-DATA-06. Ответы фиксированного архива Ethereum по полному запросу RPC."""
import json


def compact(value):
    return json.dumps(value, separators=(",", ":"), sort_keys=True)


class ArchivedRpc:
    """Возвращает только сохранённый ответ на точный запрос. Сетевого транспорта здесь нет."""

    def __init__(self):
        self.responses = {}

    def extend(self, responses):
        for key, value in responses.items():
            if key in self.responses and self.responses[key] != value:
                raise ValueError(f"Два разных ответа на запрос {key}")
            self.responses[key] = value

    def read(self, method, params):
        key = compact([method, params])
        if key not in self.responses:
            raise KeyError(f"В фиксированном наборе отсутствует запрос {key}")
        return self.responses[key]

    def batch(self, requests):
        return [self.read(method, params) for method, params in requests]
