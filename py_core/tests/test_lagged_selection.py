"""Tests for path-specific lagged predictors and sign-randomized selection."""

from __future__ import annotations

import json
import math
from itertools import pairwise

import numpy as np
import pytest

from py_core.research import dynamic_selection
from py_core.research.dynamic_selection import (
    evaluate_walk_forward,
    lagged_sign_predictors,
    run_lagged_selection_test,
)
from py_core.tools import calibrate_dynamic_selection


class FixedSignGenerator:
    def __init__(self, bits: np.ndarray) -> None:
        self.bits = np.asarray(bits, dtype=np.int8)

    def integers(self, low: int, high: int, *, size: tuple[int, int], dtype: type) -> np.ndarray:
        assert low == 0
        assert high == 2
        assert tuple(size) == self.bits.shape
        return self.bits.astype(dtype, copy=True)


def _scalar_lagged_sign_predictors(paths: np.ndarray, lags: tuple[int, ...]) -> np.ndarray:
    predictors = np.zeros((paths.shape[0], paths.shape[1], len(lags)), dtype=np.float64)
    for path_index in range(paths.shape[0]):
        for period in range(paths.shape[1]):
            for candidate, lag in enumerate(lags):
                source_period = period - lag
                if source_period >= 0:
                    value = paths[path_index, source_period]
                    predictors[path_index, period, candidate] = int(value > 0) - int(value < 0)
    return predictors


def test_lagged_predictors_have_path_specific_warmup_zero_signs_and_causality() -> None:
    paths = np.array(
        [
            [0.2, 0.0, -0.3, 0.4, 0.0, -0.2, 0.5, -0.6],
            [-1.0, 2.0, 3.0, 0.0, -4.0, 5.0, 0.0, -2.0],
        ]
    )
    lags = (1, 2)
    actual = lagged_sign_predictors(paths, lags=lags)
    expected = np.array(
        [
            [[0, 0], [1, 0], [0, 1], [-1, 0], [1, -1], [0, 1], [-1, 0], [1, -1]],
            [[0, 0], [-1, 0], [1, -1], [1, 1], [0, 1], [-1, 0], [1, -1], [0, 1]],
        ],
        dtype=np.float64,
    )

    np.testing.assert_array_equal(actual, expected)
    changed = paths.copy()
    changed[1, 4] = 4.0
    changed_predictors = lagged_sign_predictors(changed, lags=lags)
    np.testing.assert_array_equal(changed_predictors[:, :5], actual[:, :5])
    assert changed_predictors[1, 5, 0] == 1.0
    assert changed_predictors[1, 6, 1] == 1.0


def test_three_dimensional_evaluator_matches_each_two_dimensional_path_call() -> None:
    rng = np.random.default_rng(116)
    response_paths = rng.normal(size=(3, 21))
    predictors = lagged_sign_predictors(response_paths, lags=(1, 2, 4))
    kwargs = {"train_periods": 6, "validation_periods": 3, "test_periods": 3}

    combined = evaluate_walk_forward(predictors, response_paths, **kwargs)
    separate = [
        evaluate_walk_forward(predictors[index], response_paths[index : index + 1], **kwargs)
        for index in range(response_paths.shape[0])
    ]

    np.testing.assert_array_equal(combined.selected_models, np.concatenate([item.selected_models for item in separate]))
    np.testing.assert_allclose(combined.refitted_slopes, np.concatenate([item.refitted_slopes for item in separate]))
    np.testing.assert_allclose(combined.fold_payoffs, np.concatenate([item.fold_payoffs for item in separate]))
    np.testing.assert_allclose(combined.mean_payoff, np.concatenate([item.mean_payoff for item in separate]))


def test_lagged_sign_randomization_rebuilds_every_path_and_matches_independent_reconstruction(
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    observed = np.array([1.0, -1.0, 0.0, 2.0, -2.0, 1.0, 1.0, -1.0, 2.0, -2.0, 1.0])
    lags = (1, 2, 4)
    bits = np.vstack(
        (
            np.ones(observed.size),
            np.zeros(observed.size),
            np.arange(observed.size) % 2,
            (np.arange(observed.size) // 2) % 2,
        )
    ).astype(np.int8)
    signs = 2 * bits - 1
    paths = np.vstack((observed, signs * np.abs(observed)[None, :]))
    expected_predictors = _scalar_lagged_sign_predictors(paths, lags)
    kwargs = {"train_periods": 3, "validation_periods": 2, "test_periods": 2}
    original_evaluate = dynamic_selection.evaluate_walk_forward
    rebuilt_panels: list[np.ndarray] = []
    evaluated_paths: list[np.ndarray] = []

    def capture_rebuilt_panel(
        predictors: np.ndarray, response_paths: np.ndarray, **window_kwargs: int
    ) -> dynamic_selection.WalkForwardPaths:
        rebuilt_panels.append(np.array(predictors, copy=True))
        evaluated_paths.append(np.array(response_paths, copy=True))
        return original_evaluate(predictors, response_paths, **window_kwargs)

    monkeypatch.setattr(dynamic_selection, "evaluate_walk_forward", capture_rebuilt_panel)
    actual = run_lagged_selection_test(
        observed,
        lags=lags,
        **kwargs,
        n_randomizations=bits.shape[0],
        rng=FixedSignGenerator(bits),  # type: ignore[arg-type]
    )
    per_path = [
        original_evaluate(expected_predictors[index], paths[index : index + 1], **kwargs)
        for index in range(paths.shape[0])
    ]
    expected_payoffs = np.array([item.mean_payoff[0] for item in per_path])
    observed_payoff = expected_payoffs[0]
    exceedances = np.count_nonzero(expected_payoffs[1:] >= observed_payoff)
    selected = tuple(int(value) for value in per_path[0].selected_models[0])

    assert len(rebuilt_panels) == 1
    np.testing.assert_array_equal(rebuilt_panels[0], expected_predictors)
    np.testing.assert_array_equal(evaluated_paths[0], paths)
    assert actual.mean_payoff == pytest.approx(observed_payoff)
    assert actual.p_value == pytest.approx((1 + exceedances) / paths.shape[0])
    assert actual.selected_models == selected
    assert actual.switch_count == sum(a != b for a, b in pairwise(selected))


def test_lagged_selection_small_calibration_is_repeatable_and_finite() -> None:
    scenario = calibrate_dynamic_selection.LAGGED_SCENARIOS[0]
    first = calibrate_dynamic_selection.calibrate_scenario(
        scenario, repetitions=1, randomizations=3, seed=np.random.SeedSequence(20261126)
    )
    second = calibrate_dynamic_selection.calibrate_scenario(
        scenario, repetitions=1, randomizations=3, seed=np.random.SeedSequence(20261126)
    )

    assert first == second
    assert first["failures"] == {}
    assert first["valid_repetitions"] == 1
    assert first["rejection_rate"] is not None
    assert math.isfinite(first["rejection_rate"]["fraction"])
    assert math.isfinite(first["mean_oos_payoff"])
    json.dumps(first, allow_nan=False)
