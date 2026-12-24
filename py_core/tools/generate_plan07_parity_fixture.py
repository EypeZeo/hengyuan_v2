"""离线生成 PLAN-07 Python ↔ C++ 全链路一致性黄金夹具。

用法：``python -m py_core.tools.generate_plan07_parity_fixture``
产出：``native/tests/fixtures/plan07/spot_replay_parity.golden.json``

与 ``generate_strategy_spec_fixture.py`` 相同约定：夹具由机器生成、禁止手改；
漂移防护测试位于 ``py_core/tests/test_plan07_parity.py``，C++ 核验位于
``native/tests/test_plan07_parity.cpp``。
"""

from __future__ import annotations

import json
from pathlib import Path

from py_core.research.parity_harness import build_plan07_golden_fixture

_REPO_ROOT = Path(__file__).resolve().parents[2]
_SPEC_PATH = _REPO_ROOT / "native" / "tests" / "fixtures" / "strategy_spec" / "sma_crossover_btc_1h.spec.toml"
_OUT_PATH = _REPO_ROOT / "native" / "tests" / "fixtures" / "plan07" / "spot_replay_parity.golden.json"


def main() -> None:
    fixture = build_plan07_golden_fixture(_SPEC_PATH)
    _OUT_PATH.parent.mkdir(parents=True, exist_ok=True)
    _OUT_PATH.write_text(json.dumps(fixture, indent=2, allow_nan=False) + "\n", encoding="utf-8")
    print(
        f"wrote {_OUT_PATH.relative_to(_REPO_ROOT)} "
        f"({len(fixture['bars'])} bars, restart_after_bar={fixture['restart_after_bar']})"
    )


if __name__ == "__main__":
    main()
