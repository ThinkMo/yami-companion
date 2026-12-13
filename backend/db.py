from __future__ import annotations

from collections.abc import Generator

from sqlalchemy import create_engine, event, inspect, text
from sqlalchemy.orm import DeclarativeBase, Session, sessionmaker

from backend.config import settings


class Base(DeclarativeBase):
    pass


def make_engine(database_url: str | None = None):
    url = database_url or settings.database_url
    is_sqlite = url.startswith("sqlite")
    connect_args = {"check_same_thread": False} if is_sqlite else {}
    eng = create_engine(
        url,
        connect_args=connect_args,
        pool_pre_ping=not is_sqlite,
        future=True,
    )
    if is_sqlite:
        is_file_db = url != "sqlite://" and ":memory:" not in url

        @event.listens_for(eng, "connect")
        def _set_sqlite_pragmas(dbapi_conn, _connection_record):
            cursor = dbapi_conn.cursor()
            cursor.execute("PRAGMA foreign_keys=ON")
            cursor.execute("PRAGMA busy_timeout=5000")
            if is_file_db:
                cursor.execute("PRAGMA journal_mode=WAL")
            cursor.close()

    return eng


engine = make_engine()
SessionLocal = sessionmaker(bind=engine, autoflush=False, autocommit=False, expire_on_commit=False)


def init_db(target_engine=None) -> None:
    eng = target_engine or engine
    is_pg = eng.dialect.name == "postgresql"
    timestamp = "TIMESTAMP WITH TIME ZONE" if is_pg else "DATETIME"
    boolean = "BOOLEAN DEFAULT FALSE" if is_pg else "BOOLEAN DEFAULT 0"
    additions = {
        "pet_profiles": {"is_runaway": boolean, "last_action_kind": "VARCHAR(24) DEFAULT 'idle'",
                         "last_care_at": timestamp, "last_decay_at": timestamp},
        "students": {"pet_jump_seq": "INTEGER DEFAULT 0", "last_desk_check_at_desk": "BOOLEAN",
                     "last_desk_check_summary": "TEXT", "last_desk_check_at": timestamp},
        "devices": {"desk_check_seq": "INTEGER DEFAULT 0", "profile_seen_at": timestamp,
                    "profile_seen_student_id": "VARCHAR(64)"},
        "families": {"quiet_end_hour": "INTEGER DEFAULT 7", "quiet_end_minute": "INTEGER DEFAULT 0",
                     "dingtalk_app_id": "VARCHAR(128)", "dingtalk_app_secret": "VARCHAR(256)",
                     "dingtalk_class_group_id": "VARCHAR(128)"},
        "assignments": {"completion_rewarded": boolean},
        "submission_evidence": {"photo_data": "BYTEA" if is_pg else "BLOB"},
        "review_items": {"completed_at": timestamp},
        "reminders": {"delivery_device_id": "VARCHAR(64)"},
        "dictation_sessions": {"received_at": timestamp, "delivered_at": timestamp, "completed_at": timestamp},
        "dingtalk_class_groups": {"student_rules": "JSON"},
    }
    # The API and worker both initialize on startup. Serialize schema changes
    # before inspecting columns so another process cannot race a legacy upgrade.
    with eng.begin() as conn:
        if is_pg:
            conn.execute(text("SELECT pg_advisory_xact_lock(74269134)"))
        elif eng.dialect.name == "sqlite":
            conn.exec_driver_sql("BEGIN IMMEDIATE")
        Base.metadata.create_all(bind=conn)
        inspector = inspect(conn)
        for table, columns in additions.items():
            existing = {c["name"]: c["type"] for c in inspector.get_columns(table)}
            if is_pg and table == "students" and getattr(existing["textbook_version"], "length", None):
                conn.execute(text("ALTER TABLE students ALTER COLUMN textbook_version TYPE TEXT"))
            for column, definition in columns.items():
                if column in existing:
                    continue
                conn.execute(text(f"ALTER TABLE {table} ADD COLUMN {column} {definition}"))
                if table == "assignments" and column == "completion_rewarded":
                    conn.execute(text("UPDATE assignments SET completion_rewarded = completed"))


def get_db() -> Generator[Session, None, None]:
    db = SessionLocal()
    try:
        yield db
    finally:
        db.close()
