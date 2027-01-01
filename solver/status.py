import argparse
from contextlib import closing
import os
from pathlib import Path
import sqlite3
import time


def table(headers, rows):
    data = [headers, *[tuple(map(str, row)) for row in rows]]
    widths = [max(map(len, column)) for column in zip(*data)]
    for row in data:
        print("  ".join(value.ljust(width) for value, width in zip(row, widths)).rstrip())


def alive(pid):
    try:
        os.kill(pid, 0)
    except ProcessLookupError:
        return False
    except PermissionError:
        pass
    return True


def report(args):
    queue = args.queue or args.db.with_name("solves.sqlite3")
    with closing(sqlite3.connect(":memory:", uri=True)) as db:
        has_registry = args.db.exists()
        if has_registry:
            db.execute("ATTACH ? AS registry", (args.db.resolve().as_uri() + "?mode=ro",))
        db.execute("ATTACH ? AS queue", (queue.resolve().as_uri() + "?mode=ro",))
        db.execute("BEGIN")
        tables = set()
        if has_registry:
            tables = {row[0] for row in db.execute("SELECT name FROM registry.sqlite_master WHERE type='table'")}
        signals = dict(db.execute("SELECT pid,signal FROM registry.signals")) if "signals" in tables else {}
        claims = {}
        if db.execute("SELECT 1 FROM queue.sqlite_master WHERE name='solve_claims'").fetchone():
            for pid, *key in db.execute("SELECT pid,flop,pot,p1stack,p2stack FROM queue.solve_claims"):
                claims[pid] = key
        processes = []
        if "processes" in tables:
            for pid, name, cores, flop, started in db.execute(
                    "SELECT pid,name,cores,flop,started_at FROM registry.processes ORDER BY pid"):
                if alive(pid):
                    job = claims.get(pid, ["idle" if flop == "------" else flop, "-", "-", "-"])
                    processes.append((pid, name, cores, signals.get(pid, "-"), *job, started))
        counts = dict(db.execute("SELECT status,count(*) FROM queue.solves GROUP BY status"))
        jobs = []
        if args.done or args.pending:
            statuses = (["DONE"] if args.done else []) + ([""] if args.pending else [])
            for status in statuses:
                jobs.extend(db.execute("SELECT ?,flop,pot,p1stack,p2stack FROM queue.solves WHERE status=? ORDER BY rowid",
                                       (status or "PENDING", status)))
    done, running, pending = (counts.get(state, 0) for state in ("DONE", "INP", ""))
    print(f"Total {done + running + pending}    Completed {done}    In progress {running}    Pending {pending}    Left {running + pending}")
    print(f"\nProcesses {len(processes)}")
    if processes:
        table(("PID", "Name", "Cores", "Signal", "Flop", "Pot", "P1 stack", "P2 stack", "Started (UTC)"), processes)
    if jobs:
        print()
        table(("Status", "Flop", "Pot", "P1 stack", "P2 stack"), jobs)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--db", type=Path, default=Path(__file__).resolve().parents[1] / "processes.sqlite3")
    parser.add_argument("--queue", type=Path)
    parser.add_argument("--done", action="store_true")
    parser.add_argument("--pending", action="store_true")
    parser.add_argument("--watch", action="store_true")
    args = parser.parse_args()
    try:
        while True:
            if args.watch:
                print("\033[2J\033[H", end="")
            report(args)
            if not args.watch:
                return
            time.sleep(1)
    except KeyboardInterrupt:
        pass
    except sqlite3.Error as error:
        parser.error(str(error))


if __name__ == "__main__":
    main()
