from __future__ import annotations

import json
from pathlib import Path
import subprocess

import pytest
from sqlalchemy import create_engine, select
from sqlalchemy.orm import sessionmaker
from sqlalchemy.pool import StaticPool

from backend.db import Base
from backend.models import Assignment, Family, LearnerMemory, PetProfile, Student
from backend.rewards.pet_service import (
    FOOD_CATALOG,
    HABITAT_UPGRADE_COST,
    PET_BREEDS,
    RECALL_COST,
    SPECIES_FOOD_SLOTS,
    TASK_COIN_REWARDS,
)
from backend.services.migration import export_family_bundle, import_family_bundle


ROOT = Path(__file__).resolve().parents[2]
BIN_PATH = Path("/tmp/test_local_engine")


def _compile_host_binary() -> Path:
    cmd = [
        "cc",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-DYAMI_HOST_TEST",
        f"-I{ROOT / 'firmware/yami/main'}",
        f"-I{ROOT / 'firmware/esp-mosaico-vibe/projects/yami/managed_components/espressif__cjson/cJSON'}",
        str(ROOT / "tests/firmware/test_local_engine.c"),
        str(ROOT / "firmware/yami/main/yami_local_engine.c"),
        str(ROOT / "firmware/yami/main/yami_storage.c"),
        str(ROOT / "firmware/esp-mosaico-vibe/projects/yami/managed_components/espressif__cjson/cJSON/cJSON.c"),
        "-lm",
        "-o",
        str(BIN_PATH),
    ]
    res = subprocess.run(cmd, capture_output=True, text=True)
    assert res.returncode == 0, f"Compile failed:\n{res.stderr}"
    return BIN_PATH


@pytest.fixture(scope="module")
def engine_bin() -> Path:
    return _compile_host_binary()


def test_c_unit_suite_passes(engine_bin: Path):
    res = subprocess.run([str(engine_bin)], capture_output=True, text=True)
    assert res.returncode == 0, res.stderr
    assert "ALL_LOCAL_ENGINE_TESTS_PASSED" in res.stdout


def test_pet_breeds_and_food_slots_parity(engine_bin: Path):
    res = subprocess.run([str(engine_bin), "--cli", "breeds"], capture_output=True, text=True)
    assert res.returncode == 0, res.stderr
    c_breeds = json.loads(res.stdout)
    assert len(c_breeds) == 9

    by_id = {b["id"]: (key, b) for key, b in PET_BREEDS.items()}
    for idx, c_item in enumerate(c_breeds):
        key, py_meta = by_id[idx]
        assert c_item["breed_id"] == py_meta["id"]
        assert c_item["breed"] == key
        assert c_item["species"] == py_meta["species"]
        assert c_item["species_cn"] == py_meta["species_cn"]
        assert c_item["breed_cn"] == py_meta["breed_cn"]
        assert c_item["pet_name"] == py_meta["default_name"]

        expected_slots = SPECIES_FOOD_SLOTS[py_meta["species"]]
        assert len(c_item["foods"]) == 3
        for slot_idx, fkey in enumerate(expected_slots):
            fmeta = FOOD_CATALOG[fkey]
            cf = c_item["foods"][slot_idx]
            assert cf["key"] == fkey
            assert cf["cost"] == fmeta["cost"]
            assert cf["hunger"] == fmeta["hunger"]
            assert cf["happy"] == fmeta["happy"]


def test_pet_economy_decay_upgrade_and_recall_parity(engine_bin: Path):
    res = subprocess.run([str(engine_bin), "--cli", "pet-sim"], capture_output=True, text=True)
    assert res.returncode == 0, res.stderr
    sim = json.loads(res.stdout)

    # Initial defaults match pet_service.py
    init = sim["initial"]
    assert init["coins"] == 45
    assert init["hunger"] == 88
    assert init["happiness"] == 92
    assert init["habitat_lv"] == 1
    assert init["is_runaway"] is False
    assert init["recall_cost"] == RECALL_COST == 100
    assert init["next_habitat_cost"] == HABITAT_UPGRADE_COST[1] == 40

    # Feed slot 1 (星云大餐: cost 20, hunger +45 capped at 100, happy +35+8 capped at 100)
    fed1 = sim["after_feed_slot1"]
    assert fed1["coins"] == 45 - FOOD_CATALOG["星云大餐"]["cost"] == 25
    assert fed1["hunger"] == 100
    assert fed1["happiness"] == 100
    assert fed1["action_state"] == 1
    assert fed1["action_state_key"] == "eating_joy"

    # Task coin rewards match TASK_COIN_REWARDS (+20 / +15 / +20)
    assert sim["after_hw_reward"]["coins"] == 25 + TASK_COIN_REWARDS["homework_complete"]
    assert sim["after_custom_reward"]["coins"] == 45 + TASK_COIN_REWARDS["custom_task_complete"]
    assert sim["after_dict_reward"]["coins"] == 60 + TASK_COIN_REWARDS["dictation_complete"]

    # Habitat upgrades 40 / 80 / 140
    assert sim["after_upgrade_lv2"]["habitat_lv"] == 2
    assert sim["after_upgrade_lv2"]["next_habitat_cost"] == HABITAT_UPGRADE_COST[2] == 80
    assert sim["after_upgrade_lv3"]["habitat_lv"] == 3
    assert sim["after_upgrade_lv3"]["next_habitat_cost"] == HABITAT_UPGRADE_COST[3] == 140
    assert sim["after_upgrade_lv4"]["habitat_lv"] == 4
    assert sim["after_upgrade_lv4"]["next_habitat_cost"] is None

    # 72h -> hungry_sad (action_state=2), not runaway
    at_72 = sim["at_72h"]
    assert at_72["is_runaway"] is False
    assert at_72["action_state"] == 2
    assert at_72["action_state_key"] == "hungry_sad"

    # 168h -> runaway (action_state=3), blocked feed, 100-coin recall
    at_168 = sim["at_168h"]
    assert at_168["is_runaway"] is True
    assert at_168["hunger"] == 0
    assert at_168["happiness"] == 0
    assert at_168["action_state"] == 3
    assert at_168["action_state_key"] == "runaway"
    assert sim["runaway_feed_allowed"] is False

    rec = sim["after_recall"]
    assert rec["is_runaway"] is False
    assert rec["coins"] == at_168["coins"] - RECALL_COST
    assert rec["hunger"] == 65
    assert rec["happiness"] == 75
    assert rec["action_state"] == 1


def test_migration_v1_python_interop(engine_bin: Path, tmp_path: Path):
    res = subprocess.run([str(engine_bin), "--cli", "export-bundle"], capture_output=True, text=True)
    assert res.returncode == 0, res.stderr
    bundle = json.loads(res.stdout)
    assert bundle["schema_version"] == 1
    assert "api_key" not in res.stdout and "secret" not in res.stdout

    # Import C-exported bundle into Python SQLAlchemy in-memory SQLite via migration.py
    db_engine = create_engine(
        "sqlite://",
        connect_args={"check_same_thread": False},
        poolclass=StaticPool,
        future=True,
    )
    Base.metadata.create_all(bind=db_engine)
    SessionLocal = sessionmaker(bind=db_engine, autoflush=False, autocommit=False, expire_on_commit=False)
    with SessionLocal() as db:
        db.add(Family(id="fam_target", name="目标家庭"))
        db.commit()

        imp = import_family_bundle(db, "fam_target", bundle)
        assert imp["imported"] is True
        assert imp["counts"]["students"] == 2
        assert imp["counts"]["pets"] == 2
        assert imp["counts"]["assignments"] == 1
        assert imp["counts"]["learner_memories"] == 1

        # Verify pet breed & assignment survived in SQLite
        pets = list(db.scalars(select(PetProfile).where(PetProfile.family_id == "fam_target")))
        assert any(p.breed == "sakura_fox" and p.pet_name == "桃桃" for p in pets)
        asgs = list(db.scalars(select(Assignment).where(Assignment.family_id == "fam_target")))
        assert len(asgs) == 1 and asgs[0].subject == "数学"
        mems = list(db.scalars(select(LearnerMemory).where(LearnerMemory.family_id == "fam_target")))
        assert len(mems) == 1 and "数学" in mems[0].summary

        # Export from Python and roundtrip back through C importer
        py_bundle = export_family_bundle(db, "fam_target")
        py_path = tmp_path / "py_bundle.json"
        py_path.write_text(json.dumps(py_bundle, ensure_ascii=False), encoding="utf-8")

        rt = subprocess.run([str(engine_bin), "--cli", "roundtrip", str(py_path)], capture_output=True, text=True)
        assert rt.returncode == 0, rt.stderr
        rt_bundle = json.loads(rt.stdout)
        assert rt_bundle["schema_version"] == 1
        assert any(p["breed"] == "sakura_fox" and p["pet_name"] == "桃桃" for p in rt_bundle["pets"])
        assert len(rt_bundle["assignments"]) == 1
        assert len(rt_bundle["learner_memories"]) == 1

        # Also verify 36-char UUID student_id survives C migration roundtrip
        uuid_sid = "550e8400-e29b-41d4-a716-446655440000"
        py_bundle["students"][0]["id"] = uuid_sid
        py_bundle["pets"][0]["student_id"] = uuid_sid
        py_bundle["assignments"][0]["student_id"] = uuid_sid
        py_bundle["learner_memories"][0]["student_id"] = uuid_sid
        uuid_path = tmp_path / "uuid_bundle.json"
        uuid_path.write_text(json.dumps(py_bundle, ensure_ascii=False), encoding="utf-8")
        rt_uuid = subprocess.run([str(engine_bin), "--cli", "roundtrip", str(uuid_path)], capture_output=True, text=True)
        assert rt_uuid.returncode == 0, rt_uuid.stderr
        rt_u_bundle = json.loads(rt_uuid.stdout)
        assert any(p["breed"] == "sakura_fox" and p["pet_name"] == "桃桃" for p in rt_u_bundle["pets"])
        assert len(rt_u_bundle["assignments"]) == 1
        assert len(rt_u_bundle["learner_memories"]) == 1
