"""FR-DATA-06/К2. Версия исторического набора меняется вместе с его записями."""
from contextlib import closing
import gzip
import hashlib
import json
from pathlib import Path
import shutil
import sqlite3
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import aave_historical_dataset as aave
import morpho_historical_dataset as morpho
from check_aave_february import FIRST, PT
from check_report import parse_journal


def replay(binary, work, source, market, capital, target, expected_version, reject=False):
    config = work / "run.conf"
    config.write_text(f"mode=backtest\nmarket={market}\ndataset={source.name}\n"
                      f"capital={capital}\ntarget={target}\njournal=history.gz\n", encoding="utf-8")
    result = subprocess.run([binary, "--config", config], cwd=work, capture_output=True,
                            text=True, timeout=45)
    if reject:
        assert result.returncode != 0 and "верси" in result.stderr.lower(), result.stderr
    else:
        assert result.returncode == 0, (result.stdout, result.stderr)
        header, _ = parse_journal(work / "history.gz")
        assert header["dataset_version"] == expected_version, header["dataset_version"]


class HistoricalVersions(unittest.TestCase):
    def test_aave_extension_and_replay(self):
        with tempfile.TemporaryDirectory() as temp:
            work = Path(temp)
            archives = [ROOT / f"data/protocol_aave/historical-{h}.json.gz" for h in (FIRST, FIRST + 1)]
            versions = []
            for name, count in (("one", 1), ("two", 2), ("repeat", 2)):
                path = work / f"{name}.sqlite"
                digest = aave.build(path, PT, FIRST, archives[:count])
                with closing(sqlite3.connect(path)) as db:
                    meta = dict(db.execute("SELECT name,value FROM aave_meta"))
                    self.assertEqual(digest, meta["sha256"])
                versions.append((meta["version"], digest))
            self.assertNotEqual(versions[0][1], versions[1][1])
            self.assertNotEqual(versions[0][0], versions[1][0])
            self.assertEqual(versions[1], versions[2])

            def check(version, reject=False):
                replay(BINARY, work, path, f"aave-v3:{PT}", 1000, .6, version, reject)

            check(versions[2][0])
            with closing(sqlite3.connect(path)) as db, db:
                db.execute("UPDATE aave_meta SET value=? WHERE name='version'", (versions[0][0],))
            check(versions[0][0], reject=True)
            old = f"aave-rpc-{FIRST}-v1"
            with closing(sqlite3.connect(path)) as db, db:
                db.execute("DELETE FROM aave_meta WHERE name='schema'")
            check(versions[0][0], reject=True)
            with closing(sqlite3.connect(path)) as db, db:
                db.execute("UPDATE aave_meta SET value=? WHERE name='version'", (old,))
            check(old)

    def test_published_july_aave_and_one_block_predecessor(self):
        from check_aave_paper_archive import DATA, HEIGHT, PT as july_pt
        from check_aave_resume import FOLLOWUP

        old = f"aave-rpc-{HEIGHT}-v1"
        with tempfile.TemporaryDirectory() as temp:
            work = Path(temp)
            for i, archives in enumerate(([DATA], [DATA, FOLLOWUP])):
                path = work / f"july-{i}.sqlite"
                aave.build(path, july_pt, HEIGHT, archives)
                with closing(sqlite3.connect(path)) as db, db:
                    db.execute("DELETE FROM aave_meta WHERE name='schema'")
                    db.execute("UPDATE aave_meta SET value=? WHERE name='version'", (old,))
                replay(BINARY, work, path, f"aave-v3:{july_pt}", 1000, .6, old)
            # Новый проверочный хеш вложен в файл, но прежнее имя выпуска уже закреплено.
            with closing(sqlite3.connect(path)) as db, db:
                db.execute("UPDATE aave_blocks SET snapshot=snapshot || ' ' WHERE number=?", (HEIGHT,))
                digest = hashlib.sha256()
                for record, in db.execute("SELECT snapshot FROM aave_blocks ORDER BY number"):
                    digest.update((record + "\n").encode())
                db.execute("UPDATE aave_meta SET value=? WHERE name='sha256'", (digest.hexdigest(),))
            replay(BINARY, work, path, f"aave-v3:{july_pt}", 1000, .6, old, reject=True)

    def test_ten_block_morpho_revised_rate(self):
        import historical_dataset as historical

        with tempfile.TemporaryDirectory() as temp:
            work = Path(temp)
            historical.build(work)
            manifest = work / "historical-morpho-v1.manifest"
            original = dict(line.split("=", 1) for line in manifest.read_text().splitlines())

            # Та же серия с одной поправкой к ставке непосредственно перед расчётом.
            rates = list(historical.rates())
            i = max(i for i, row in enumerate(rates) if row[0] < historical.BLOCKS.start)
            rates[i] = (*rates[i][:-1], str(int(rates[i][-1]) + 1))
            edited = work / "revised"
            with patch.object(historical, "rates", return_value=iter(rates)):
                historical.build(edited)
            manifest = edited / manifest.name
            revised = dict(line.split("=", 1) for line in manifest.read_text().splitlines())
            self.assertNotEqual(original["sha256"], revised["sha256"])
            self.assertNotEqual(original["version"], revised["version"])
            replay(BINARY, edited, manifest, historical.MARKET, 1000, .6, revised["version"])
            manifest.write_text(manifest.read_text().replace(revised["version"], original["version"]),
                                encoding="ascii")
            replay(BINARY, edited, manifest, historical.MARKET, 1000, .6, original["version"], reject=True)

    def test_morpho_revised_rate_and_replay(self):
        with tempfile.TemporaryDirectory() as temp:
            work = Path(temp)
            height = morpho.EARLY
            original = morpho.build(work, height)
            self.assertEqual(original, morpho.build(work, height))
            source = work / "sources"
            source.mkdir()
            for name in (f"paper-rpc-{height}.json.gz", f"backtest-rpc-{height}.json.gz"):
                shutil.copyfile(morpho.DATA / name, source / name)
            # Имитируем выпуск новой редакции исходной ставки с новым закреплённым SHA.
            rates = source / f"rates-{height}.json.gz"
            payload = json.loads(gzip.decompress((morpho.DATA / rates.name).read_bytes()))
            change = next(row for row in reversed(payload["logs"])
                          if row["topics"][0] == morpho.UPDATE_IMPLIED_RATE)
            change["data"] = f"0x{int(change['data'], 16) + 1:064x}"
            raw = gzip.compress(json.dumps(payload).encode(), mtime=0)
            rates.write_bytes(raw)
            with patch.object(morpho, "DATA", source), patch.dict(
                    morpho.SOURCE_SHA256, {rates.name: hashlib.sha256(raw).hexdigest()}):
                updated = morpho.build(work / "revised", height)
            fields = dict(line.split("=", 1) for line in updated.read_text().splitlines())
            previous = dict(line.split("=", 1) for line in original.read_text().splitlines())
            self.assertNotEqual(fields["sha256"], previous["sha256"])
            self.assertNotEqual(fields["version"], previous["version"])

            def check(version, reject=False):
                replay(BINARY, updated.parent, updated, morpho.MARKETS[height][0], 100, .001, version, reject)

            def manifest():
                updated.write_text("".join(f"{key}={value}\n" for key, value in fields.items()), encoding="ascii")

            check(fields["version"])
            fields["version"] = previous["version"]
            manifest()
            check(fields["version"], reject=True)
            database = updated.parent / fields["file"]
            old = f"morpho-history-{height}-v1"
            with closing(sqlite3.connect(database)) as db, db:
                db.execute("UPDATE metadata SET value='1' WHERE key='schema'")
                db.execute("UPDATE metadata SET value=? WHERE key='version'", (old,))
            fields.update(schema="1", version=old, sha256=hashlib.sha256(database.read_bytes()).hexdigest())
            manifest()
            check(old)

            # Формат имени версии обоих генераторов Morpho требует схемы 2.
            for reserved in (previous["version"], "historical-morpho-v2-" + previous["sha256"]):
                with self.subTest(version=reserved):
                    with closing(sqlite3.connect(database)) as db, db:
                        db.execute("UPDATE metadata SET value=? WHERE key='version'", (reserved,))
                    fields.update(version=reserved, sha256=hashlib.sha256(database.read_bytes()).hexdigest())
                    manifest()
                    check(reserved, reject=True)


if __name__ == "__main__":
    BINARY = Path(sys.argv.pop(1)).resolve()
    unittest.main()