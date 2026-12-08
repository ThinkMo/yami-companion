from __future__ import annotations

import json

import pytest
from sqlalchemy import delete, select

from backend.config import settings
from backend.mcp_server import handle_jsonrpc_message
from backend.models import Assignment, Family, Student


def _call(db, name, **arguments):
    response = handle_jsonrpc_message(
        db,
        {
            "jsonrpc": "2.0",
            "id": 1,
            "method": "tools/call",
            "params": {"name": name, "arguments": arguments},
        },
    )["result"]
    return response["isError"], json.loads(response["content"][0]["text"])


@pytest.mark.parametrize("tool", ["yami_list_students", "yami_export_family_bundle"])
def test_unknown_family_does_not_disclose_another_family(db_session, tool):
    assert _call(db_session, tool, family_id="missing-family") == (
        True, {"error": "family_not_found"}
    )


@pytest.mark.parametrize(
    ("scope", "error"),
    [
        ({"family_id": "missing-family", "student_id": "stu_he"}, "family_not_found"),
        ({"family_id": "fam_a"}, "student_id_required"),
        ({"family_id": "fam_a", "student_id": "stu_other"}, "student_not_found_in_family"),
    ],
)
def test_assignments_require_unambiguous_scope(db_session, scope, error):
    assert _call(db_session, "yami_add_assignment", subject="数学", content="练习册第 3 页", **scope) == (
        True, {"error": error}
    )
    assert db_session.scalar(select(Assignment)) is None


def test_explicit_student_within_a_multi_student_family(db_session):
    error, payload = _call(
        db_session, "yami_add_assignment", family_id="fam_a", student_id="stu_le",
        subject="数学", content="练习册第 3 页",
    )
    assert error is False
    assignment = db_session.get(Assignment, payload["assignment_id"])
    assert (assignment.family_id, assignment.student_id) == ("fam_a", "stu_le")


def test_roster_and_export_allow_multiple_students(db_session, monkeypatch):
    monkeypatch.setattr(settings, "family_id", "fam_a")
    list_error, roster = _call(db_session, "yami_list_students")
    export_error, bundle = _call(db_session, "yami_export_family_bundle", family_id="fam_a")
    assert list_error is False and export_error is False
    assert roster["family_id"] == "fam_a"
    assert {student["id"] for student in roster["students"]} == {"stu_he", "stu_le"}
    assert {student["id"] for student in bundle["students"]} == {"stu_he", "stu_le"}


def test_missing_default_family_requires_selection_when_multiple_exist(db_session, monkeypatch):
    monkeypatch.setattr(settings, "family_id", "missing-configured-family")
    assert _call(db_session, "yami_list_students") == (True, {"error": "family_id_required"})


def test_unconfigured_single_family_and_student_are_inferred(db_session, monkeypatch):
    monkeypatch.setattr(settings, "family_id", "fam_a")
    db_session.execute(delete(Student).where(Student.family_id == "fam_a"))
    db_session.execute(delete(Family).where(Family.id == "fam_a"))
    db_session.commit()

    error, payload = _call(db_session, "yami_get_today_overview")
    assert error is False
    assert (payload["family_id"], payload["student_id"]) == ("fam_b", "stu_other")
