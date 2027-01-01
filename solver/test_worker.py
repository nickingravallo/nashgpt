from contextlib import closing
import json
from pathlib import Path
import sqlite3
import subprocess
import sys
import tempfile
import time
import unittest

ROOT = Path(__file__).resolve().parent
CLI = ROOT / "build/turbofire"


class WorkerTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.db = Path(tmp.name) / "processes.sqlite3"
        self.queue = self.db.with_name("solves.sqlite3")
        self.hand = self.db.with_name("range.csv")
        self.hand.write_text("hand,weight\nAA,1\nKK,1\n")
        self.query("""CREATE TABLE solves (
            flop TEXT, pot INTEGER, p1stack INTEGER, p2stack INTEGER, status TEXT DEFAULT '',
            PRIMARY KEY(flop,pot,p1stack,p2stack))""")
        self.invoke("init")

    def query(self, sql, args=(), db=None):
        with closing(sqlite3.connect(db or self.queue)) as conn, conn:
            return conn.execute(sql, args).fetchall()

    def invoke(self, *args):
        return subprocess.check_output([CLI, *args, "--db", self.db], text=True)

    def start(self, iterations=1):
        proc = subprocess.Popen([CLI, "worker", "--config", ROOT / "turbofire.conf",
                                 "--db", self.db, "--bets", "none", "--iterations", str(iterations),
                                 "--p1-range", self.hand, "--p2-range", self.hand],
                                stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
        self.addCleanup(proc.stderr.close)
        self.addCleanup(proc.wait)
        self.addCleanup(proc.kill)
        return proc

    def output(self, proc):
        directories = list((self.queue.parent / "results").glob(f"worker-{proc.pid}-*"))
        self.assertEqual(len(directories), 1)
        self.assertTrue(directories[0].is_dir())
        return directories[0]

    def results(self, proc):
        self.assertEqual(proc.wait(timeout=15), 0, proc.stderr.read())
        files = list(self.output(proc).iterdir())
        for path in files:
            self.assertEqual(path.suffix, ".json")
        return [json.loads(path.read_text()) for path in files]

    def wait_for(self, condition, *workers):
        deadline = time.monotonic() + 15
        while not condition():
            for proc in workers:
                if proc.poll() is not None:
                    self.fail(proc.stderr.read())
            if time.monotonic() > deadline:
                self.fail(self.invoke("status") + str(self.query("SELECT * FROM solves")))
            time.sleep(.01)

    def add(self, stack):
        self.query("INSERT INTO solves(flop,pot,p1stack,p2stack) VALUES('AsKdQh',20,90,?)", (stack,))

    def states(self):
        return [row[0] for row in self.query("SELECT status FROM solves ORDER BY rowid")]

    def test_drain_and_wait(self):
        for stack in range(80, 88):
            self.add(stack)
        a, b = self.start(), self.start()
        self.wait_for(lambda: self.states() == ["DONE"] * 8 and
                      len(self.query("SELECT * FROM signals", db=self.db)) == 2, a, b)
        self.invoke("signal", "all", "pause")
        self.add(88)
        time.sleep(.4)
        self.assertEqual(self.states()[-1], "")
        self.invoke("signal", "all", "GO")
        self.wait_for(lambda: self.states() == ["DONE"] * 9, a, b)
        self.invoke("signal", "all", "FINISH")
        results = self.results(a) + self.results(b)
        self.assertNotEqual(self.output(a), self.output(b))
        self.assertEqual(sorted(r["p2stack"] for r in results), list(range(80, 89)))
        self.assertEqual(self.query("SELECT * FROM signals", db=self.db), [])
        self.assertEqual(self.query("SELECT * FROM solve_claims"), [])

    def test_repeated_solve_gets_separate_files(self):
        self.add(90)
        proc = self.start()
        self.wait_for(lambda: self.states() == ["DONE"], proc)
        directory = self.output(proc)
        first = directory / "run-1-AsKdQh-20-90-90.json"
        saved = first.read_bytes()
        self.query("UPDATE solves SET status=''")
        self.wait_for(lambda: self.states() == ["DONE"], proc)
        self.invoke("signal", str(proc.pid), "FINISH")
        self.assertEqual([r["board"] for r in self.results(proc)], ["AsKdQh", "AsKdQh"])
        self.assertEqual(first.read_bytes(), saved)
        self.assertTrue((directory / "run-2-AsKdQh-20-90-90.json").is_file())

    def test_output_survives_restart(self):
        self.add(90)
        first = self.start()
        self.wait_for(lambda: self.states() == ["DONE"], first)
        path, = self.output(first).glob("*.json")
        saved = path.read_bytes()
        self.assertEqual(json.loads(saved)["p2stack"], 90)
        self.invoke("signal", str(first.pid), "FINISH")
        self.results(first)
        self.add(91)
        second = self.start()
        self.wait_for(lambda: self.states() == ["DONE", "DONE"], second)
        self.invoke("signal", str(second.pid), "FINISH")
        self.assertEqual([r["p2stack"] for r in self.results(second)], [91])
        self.assertEqual(path.read_bytes(), saved)

    def test_output_error_does_not_claim(self):
        self.add(90)
        (self.queue.parent / "results").write_text("occupied")
        proc = self.start()
        self.assertNotEqual(proc.wait(timeout=10), 0)
        self.assertIn("results", proc.stderr.read())
        self.assertEqual(self.states(), [""])

    def test_pause_and_finish(self):
        self.add(91)
        self.add(92)
        proc = self.start(50)
        self.wait_for(lambda: self.states() == ["INP", ""], proc)
        self.invoke("signal", str(proc.pid), "PAUSE")
        time.sleep(.3)
        self.assertEqual(self.states(), ["INP", ""])
        report = subprocess.check_output([sys.executable, ROOT / "status.py", "--db", self.db, "--pending"], text=True)
        self.assertIn("In progress 1    Pending 1", report)
        self.assertRegex(report, rf"{proc.pid}\s+turbofire\s+\d+\s+PAUSE\s+AsKdQh\s+20\s+90\s+91")
        self.assertIn("PENDING", report)
        self.invoke("signal", str(proc.pid), "FINISH")
        self.assertEqual([r["p2stack"] for r in self.results(proc)], [91])
        self.assertEqual(self.states(), ["DONE", ""])

    def test_writer_lock_and_invalid_job(self):
        self.query("INSERT INTO solves VALUES('AsAsAs',20,90,90,'')")
        self.add(90)
        with closing(sqlite3.connect(self.queue)) as writer, writer:
            writer.execute("BEGIN IMMEDIATE")
            proc = self.start()
            time.sleep(.2)
            self.assertIsNone(proc.poll())
            self.assertEqual(self.states(), ["", ""])
        self.wait_for(lambda: self.states() == ["", "DONE"], proc)
        self.invoke("signal", "all", "FINISH")
        self.assertEqual([r["board"] for r in self.results(proc)], ["AsKdQh"])
        report = subprocess.check_output([sys.executable, ROOT / "status.py", "--db", self.db, "--done"], text=True)
        self.assertIn("Completed 1", report)
        self.assertRegex(report, r"DONE\s+AsKdQh\s+20\s+90\s+90")

    def test_crash_stop_and_reclaim(self):
        self.add(90)
        self.add(91)
        a, b = self.start(100000), self.start(100000)
        self.wait_for(lambda: self.states() == ["INP", "INP"], a, b)
        self.assertEqual({r[0] for r in self.query("SELECT pid FROM solve_claims")}, {a.pid, b.pid})
        a.kill()
        a.wait(timeout=10)
        c = self.start(100000)
        self.wait_for(lambda: {r[0] for r in self.query("SELECT pid FROM solve_claims")} == {b.pid, c.pid}, b, c)
        self.query("UPDATE signals SET signal='STOP' WHERE pid=?", (b.pid,), self.db)
        self.assertEqual(self.results(b), [])
        self.assertCountEqual(self.states(), ["INP", ""])
        c.terminate()
        self.assertEqual(c.wait(timeout=15), 143)
        self.assertEqual(self.states(), ["", ""])
        self.assertEqual(self.query("SELECT * FROM processes", db=self.db), [])
        self.assertEqual(self.query("SELECT * FROM solve_claims"), [])


if __name__ == "__main__":
    unittest.main()
