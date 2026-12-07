"""FR-RISK-01/02/04/16. Цепочка MetaOracleDeviationTimelock PT-sUSDe-5FEB2026."""
from protocol_snapshot import UnsupportedOracle, address

ROOT_SHA = "9ffa898fbb7a84bc0753120c6020f933c6ef49e013adc259957a7bb68f159a57"
PRIMARY_SHA = "bc389728c9e034e9c950a76b6fdb535627d0a7df829597c62e186991cd57eea7"
BACKUP_SHA = "ab1e66b26acdc0d2813d086debc8a04b4e4f05dc074c057f7d32dd56f5c2947d"
TWAP_SHA = "70bddaad7480ad8361725c6c7cb4f85678cc7ca6eb46eda0c3fc32173340981f"


def read_inputs(out, call, code_hash, rpc):
    """Получает источники и таймеры в блоке снимка. Проверяет обе цены до выбора активной ветви."""
    root = out["oracle"]
    primary = address(call(root, "bd8f238e")[0])
    backup = address(call(root, "836efd31")[0])
    active = address(call(root, "2289445e")[0])
    for target, expected in ((primary, PRIMARY_SHA), (backup, BACKUP_SHA)):
        if code_hash(target) != expected:
            raise UnsupportedOracle(f"Неизвестный источник MetaOracle {target}")

    # Проверенные runtime двух MorphoChainlinkOracleV2 фиксируют нулевые vault и неиспользуемые фиды.
    twap = address(call(primary, "f50a4718")[0])
    if code_hash(twap) != TWAP_SHA or address(call(backup, "f50a4718")[0]) != twap:
        raise UnsupportedOracle(f"Неизвестный фид TWAP MetaOracle: {twap}")
    usde = address(call(backup, "dc53858c")[0])
    usdc = address(call(backup, "56095e11")[0])
    market = address(call(twap, "80f55605")[0])
    sy, pt, yt = map(address, call(market, "2c8ce6bc", words=3))
    if pt != out["collateral_token"] or call(twap, "0aa33a24")[0] != 1:
        raise ValueError("Фид MetaOracle не соответствует залогу PT_TO_ASSET")
    expiry, = call(market, "e184c9be")
    window, = call(twap, "26d89545")
    if not window:
        raise ValueError("Пустое окно TWAP MetaOracle")
    offset, length, before, now = call(market, "883bdbfd", (32, 2, window, 0), words=4)
    if (offset, length) != (32, 2) or before > now:
        raise ValueError("Непригодные наблюдения Pendle MetaOracle")

    def round_data(feed):
        _, answer, _, updated, _ = call(feed, "feaf968c", words=5)
        if not 0 < answer < 2**255 or updated > out["timestamp"]:
            raise ValueError(f"Некорректный ответ фида {feed}")
        return answer, updated

    pt_price, updated = round_data(twap)
    usde_price, usde_updated = round_data(usde)
    usdc_price, usdc_updated = round_data(usdc)
    scale, = call(primary, "ce4b5bbe")
    backup_scale, = call(backup, "ce4b5bbe")
    primary_price = scale * pt_price
    backup_price = backup_scale * pt_price * usde_price // usdc_price
    if (primary_price != call(root, "362a07ae")[0] or backup_price != call(root, "ad891006")[0]
            or active not in (primary, backup)
            or int(out["oracle_price"]) != (primary_price if active == primary else backup_price)):
        raise ValueError("Цены оракулов расходятся с формулами MetaOracle")

    threshold, = call(root, "d94ad837")
    challenge, = call(root, "498e8b6e")
    recovery, = call(root, "d83ed440")
    switch_at, = call(root, "ccc1b9cd")
    idx, = call(sy, "3ba0b9a9")
    stored, = call(yt, "d2a3584e")
    cached, = call(yt, "516399df")
    last_block, = call(yt, "60e0a9e1")
    out.update(oracle_type="meta_pendle_twap", base_feed=twap, expiry=expiry, pendle_market=market,
               feed_updated_at=updated, twap_seconds=window, twap_cumulative_before=str(before),
               twap_cumulative_now=str(now), twap_scale=str(scale), twap_sy_index=str(idx),
               twap_py_index=str(stored), twap_index_cached=int(bool(cached) and last_block == out["block_number"]),
               reserve_price=str(backup_price), meta_backup_numerator=str(backup_scale * usde_price),
               meta_backup_denominator=str(usdc_price), meta_primary=primary, meta_backup=backup, meta_active=active,
               meta_usde_feed=usde, meta_usdc_feed=usdc, meta_threshold_wad=str(threshold),
               meta_challenge_seconds=challenge, meta_healing_seconds=recovery, meta_challenge_expires=switch_at)
    if active == backup or switch_at:
        from chainlink_age import stale_round
        out["stale_oracle_feed"] = any(stale_round(rpc, out["block_hash"], out["timestamp"], feed, age)
                                       for feed, age in ((usde, usde_updated), (usdc, usdc_updated)))
    if switch_at:
        out["switch_at"] = switch_at
