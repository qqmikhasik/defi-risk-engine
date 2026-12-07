"""Сетевой курсор Morpho и подтверждённые кадры транспорта (FR-MODE-08)."""
from collections import deque
from dataclasses import asdict
import fcntl
import json
import os
import sqlite3
import stat


class NetworkCheckpoint:
    """Сохраняет курсор и принятые запросы одного события в общей транзакции."""

    def __init__(self, path, lease=None):
        self.path = path
        self.lock = os.dup(lease) if lease is not None else os.open(path, os.O_RDWR | os.O_CREAT | os.O_NOFOLLOW, 0o600)
        self.db = None
        try:
            fcntl.flock(self.lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
            info = os.fstat(self.lock)
            if not os.path.samestat(info, os.lstat(path)) or not stat.S_ISREG(info.st_mode) or info.st_nlink != 1:
                raise ValueError("Для сетевой точки требуется отдельный обычный файл")
            self.db = sqlite3.connect(path)
            self.db.execute("PRAGMA trusted_schema=OFF")
            if info.st_size == 0:
                self.db.executescript("""
                    BEGIN IMMEDIATE;
                    PRAGMA application_id=1146242354;
                    CREATE TABLE meta(key TEXT PRIMARY KEY, value TEXT NOT NULL);
                    CREATE TABLE batches(id INTEGER PRIMARY KEY, frames TEXT NOT NULL);
                    CREATE TABLE blocks(number INTEGER PRIMARY KEY, header TEXT, observation TEXT);
                    CREATE TABLE quotes(request TEXT PRIMARY KEY, response TEXT);
                    COMMIT;
                """)
            elif self.db.execute("PRAGMA application_id").fetchone() != (1146242354,):
                raise ValueError("Чужой файл на месте сетевой точки восстановления")
            self.last = self.db.execute("SELECT coalesce(max(id),0) FROM batches").fetchone()[0]
            self.batch = 1
            self.frames = deque()
            self._read_batch()
        except BaseException:
            self.close()
            raise

    def close(self):
        if self.db is not None:
            self.db.close()
        os.close(self.lock)

    def finish_session(self):
        try:
            empty = self.db.execute("SELECT 1 FROM batches LIMIT 1").fetchone() is None
            if empty and os.path.samestat(os.fstat(self.lock), os.lstat(self.path)):
                self.path.unlink()
        finally:
            self.close()

    def identity(self, request, source, recording):
        # RPC-ссылки могут содержать ключи; сеть при продолжении проверяется по хешам блоков.
        value = json.dumps([request[1:4], source, str(recording.resolve()) if recording else None])
        old = self.db.execute("SELECT value FROM meta WHERE key='identity'").fetchone()
        if self.last and old != (value,):
            raise ValueError("Рынок, счёт или путь записи отличаются от незавершённого прогона")
        with self.db:
            self.db.execute("INSERT OR REPLACE INTO meta VALUES('identity',?)", (value,))

    def _read_batch(self):
        if self.batch <= self.last:
            row = self.db.execute("SELECT frames FROM batches WHERE id=?", (self.batch,)).fetchone()
            if not row:
                raise ValueError("Пропущен подтверждённый пакет доставки")
            self.frames = deque(json.loads(row[0]))

    @property
    def replaying(self):
        return self.batch <= self.last

    def recorded(self, request):
        if not self.frames:
            raise ValueError("Запрос за границей подтверждённого события")
        key, response = self.frames.popleft()
        if request != key:
            raise ValueError("Настройки или запрос расходятся с сетевой точкой восстановления")
        return response

    def accepted_replay(self):
        if self.frames:
            raise ValueError("Повтор пропустил запросы подтверждённого события")
        self.batch += 1
        self._read_batch()

    def history(self):
        for (frames,) in self.db.execute("SELECT frames FROM batches ORDER BY id"):
            yield from json.loads(frames)

    def exchange(self, request, produce):
        """FR-MODE-08. Aave фиксирует ответ до передачи в C++, включая котировки."""
        if self.replaying:
            response = self.recorded(request)
            self.accepted_replay()
            return response
        response = produce()
        with self.db:
            self.db.execute("INSERT INTO batches(frames) VALUES (?)",
                            (json.dumps([[request, response]]),))
        return response

    def restore(self, stream, header_type, delivery_type):
        def delivery(fields):
            return delivery_type(**{**fields, "header": header_type(**fields["header"])})

        cursor = json.loads(self.db.execute("SELECT value FROM meta WHERE key='cursor'").fetchone()[0])
        stream.source = cursor["source"] if cursor["source"] < len(stream.nodes) else 0
        stream.paused = cursor["paused"]
        stream.unknown_ancestor = cursor["unknown"]
        for number, head, observation in self.db.execute("SELECT * FROM blocks ORDER BY number"):
            header = header_type(**json.loads(head))
            stream.accepted[number] = header
            stream.observations[header.hash] = json.loads(observation)
        for key, response in self.db.execute("SELECT request,response FROM quotes"):
            stream.quotes[tuple(json.loads(key))] = json.loads(response)
        stream.astate = delivery(cursor["state"])
        stream.queued = deque(delivery(item) for item in cursor["queue"])

    def commit(self, stream, frames):
        state = stream.astate
        cursor = {"source": stream.source, "paused": stream.paused, "unknown": stream.unknown_ancestor,
                  "state": asdict(state), "queue": [asdict(item) for item in stream.queued]}
        with self.db:
            self.db.execute("INSERT INTO batches(frames) VALUES (?)", (json.dumps(frames),))
            self.db.execute("INSERT OR REPLACE INTO meta VALUES('cursor',?)", (json.dumps(cursor),))
            self.db.execute("DELETE FROM blocks WHERE number>?", (state.header.number,))
            self.db.execute("INSERT OR REPLACE INTO blocks VALUES(?,?,?)", (
                state.header.number, json.dumps(asdict(state.header)), json.dumps(state.observation)))
            for key, _ in frames:
                if key[0] == "QUOTE" and tuple(key[1:]) in stream.quotes:
                    self.db.execute("INSERT OR REPLACE INTO quotes VALUES(?,?)", (
                        json.dumps(key[1:]), json.dumps(stream.quotes[tuple(key[1:])])))
