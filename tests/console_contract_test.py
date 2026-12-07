"""FR-OUT-01…03, FR-POS-04/К2. Консоль и gzip-журнал реальных запусков --config."""
import gzip
import hashlib
import json
from pathlib import Path
import re
import sqlite3
import subprocess
import sys
import tempfile

from aave_cli_test import create_fixture
from aave_source_test import KNOWN
from check_modes_cli import base_settings, run_config, transport_environment


def records(path):
    raw = gzip.decompress(path.read_bytes())
    head, *events = map(json.loads, raw.splitlines())
    return head, events, hashlib.sha256(raw).hexdigest()


def check_legend(output, aave):
    legend = re.split(r"^\[\d+\]|^Фактор риска|^Aave HF_wad=", output, maxsplit=1, flags=re.M)[0]
    names = (
        "Время события", "Блок", "Событие", "залог PT", "долг USDC", "свободные USDC", "LTV",
        "HF", "нижняя граница", "верхняя граница", "действующая цель", "вероятность ликвидации",
        "резервный LTV", "до переключения (с)", "depeg", "L_U", "остаток при выходе USDC",
        "остаток в погашение USDC", "комиссия USDC", "газ USDC", "проскальзывание USDC",
        "блок сравнения", "выход по оракулу", "скидка", "выручка USDC")
    report = json.loads(output.splitlines()[-1])
    report_metrics = [k for k in report if k not in ("type","costs","fallbacks")]
    report_metrics.extend(report["costs"])
    protocol = ("HF_wad", "LT_bps", "collateral_base", "debt_base", "L_U_wad", "Ревизия") if aave else ()
    for name in (*names, *report_metrics, *protocol):
        lines = [line.lower().replace(name.lower(), "") for line in legend.splitlines()
                 if name.lower() in line.lower()]
        assert any(re.search("[а-яё]{4,}", line) for line in lines), (name,legend)


def threshold_rows(binary, folder):
    folder.mkdir()
    times = (1000,1059,1060,1599,1600,2200)
    def market_data(row,i):
        row.update(timestamp=times[i-1], maturity=31536000, revision=12, implementation=KNOWN[12],
                   pt_price=100000000, account_hf=10**18, discount_updates=0)
    pt, dataset = create_fixture(folder, market_data)
    outcomes = {}
    for mode in ("live", "paper-trading", "backtest"):
        for interval in (None,1) if mode != "backtest" else (None,):
            fields = dict(mode=mode, market="aave-v3:"+pt)
            if mode == "backtest":
                fields["dataset"] = dataset
            else:
                fields.update(recording=dataset, rpc="https://example.invalid")
            if mode == "live":
                fields["account"]="0x"+"33"*20
            else:
                fields["capital"]="100"
            if interval:
                fields["interval_minutes"]=str(interval)
            out = run_config(binary,folder,fields)
            assert out.returncode==0, out.stderr
            path=folder/"decisions.jsonl.gz"
            head,events,checksum=records(path)
            check_legend(out.stdout,True)
            assert "Фактор риска: изменение ставки дисконта Aave." in out.stdout.splitlines()
            assert head["start_block"]==events[0]["block"]
            assert head["settings"]==dict(mode=mode,market="aave-v3:"+pt,account=fields.get("account"),
                                         capital_usdc="0" if mode=="live" else "100000000",
                                         target_ltv=.8,epsilon=.0001,depeg=None,interval_minutes=interval or 10)
            assert head["network"]=="synthetic" and head["provenance"]=="synthetic_aave"
            assert out.stdout.count("Держать позицию")==0
            changed, = [e for e in events if "изменена ставка" in e["reason"]]
            b=changed["block"]
            warning, = [line for line in out.stdout.splitlines() if "изменена ставка" in line]
            assert warning.startswith(f'[{b["timestamp"]}] Предупреждение на блоке {b["number"]}.')
            assert "L_U_wad=" in warning and "HF_wad=" in warning
            if mode=="backtest":
                with sqlite3.connect(dataset) as db:
                    meta=dict(db.execute("SELECT name,value FROM aave_meta"))
                assert head["dataset_version"]==meta["version"] and head["dataset_sha256"]==meta["sha256"]
                assert run_config(binary,folder,fields).returncode==0 and checksum==records(path)[2]
                assert re.search(r"^\[1000\] Обработан блок 1",out.stdout,re.M)
                assert "Итоговое состояние." in out.stdout
            else:
                actual=[int(t) for t in re.findall(r"^\[(\d+)\] Состояние на блоке",out.stdout,re.M)]
                expected=[1000,1060,1599,2200] if interval else [1000,1600,2200]
                assert actual==expected,(mode,interval,actual)
                assert not re.search(r"^Aave HF_wad=", out.stdout, re.M), (mode,interval)
            outcomes[mode]=head
    return outcomes


def paired_cli(binary, examples, folder):
    with tempfile.TemporaryDirectory(dir=folder) as w:
        directory=Path(w)
        data=threshold_rows(binary,directory/"aave")
        # Второй протокол использует собственный набор и тот же формат заголовка и позиции.
        fields=base_settings(examples)["backtest"]
        result=run_config(binary,directory,fields)
        assert result.returncode==0, result.stderr
        head,events,_=records(directory/"decisions.jsonl.gz")
        check_legend(result.stdout,False)
        cmake=(examples.parent/"CMakeLists.txt").read_text(encoding="utf-8")
        version=re.search(r"project\(defi-risk-engine\s+VERSION\s+(\S+)",cmake).group(1)
        for h in [head,*data.values()]:
            assert h["program_version"]==version and h["schema_version"]==1
            assert set(h["initial_position"])==set(head["initial_position"])
        manifest=dict(line.split("=",1) for line in fields["dataset"].read_text().splitlines())
        assert head["dataset_version"]==manifest["version"] and head["dataset_sha256"]==manifest["sha256"]
        assert events and head["settings"]["market"]!=data["backtest"]["settings"]["market"]

        # Эталонные решения каждого вида сверяются с фактическими значениями в журнале.
        environment=transport_environment(directory/"transport")
        fields=base_settings(examples)["live"]
        result=run_config(binary,directory,{**fields,"target":".5","depeg":".1"},
                          {**environment,"DRE_TEST_WIRE_SCENARIO":"recommendations"})
        assert result.returncode==0, result.stderr
        _,events,_=records(directory/"decisions.jsonl.gz")
        assert "Фактор риска: рост долга и depeg." in result.stdout.splitlines()
        assert {e["decision"]["action"] for e in events}=={"hold","reduce_leverage","increase_leverage","close"}
        for event in events:
            d=event["decision"]
            lines=[line for line in result.stdout.splitlines()
                   if line.startswith(f'[{event["block"]["timestamp"]}] {event["recommendation"]}.')]
            if d["action"]=="hold":
                assert not lines
            else:
                assert len(lines)==1 and d["reason"] in lines[0]
                for name,key in (("LTV","ltv"),("нижняя граница","lower_ltv"),
                                 ("верхняя граница","upper_ltv"),("действующая цель","effective_target_ltv")):
                    value=re.search(re.escape(name)+r" ([0-9.eE+-]+)",lines[0])
                    assert value and float(value[1])==d[key],(name,lines[0])


if __name__=="__main__":
    with tempfile.TemporaryDirectory() as tmp:
        paired_cli(Path(sys.argv[1]).resolve(),Path(sys.argv[2]).resolve(),Path(tmp))
