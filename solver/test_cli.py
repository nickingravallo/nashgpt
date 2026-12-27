import json
import math
from pathlib import Path
import signal
import sqlite3
import subprocess
import tempfile
import time
import unittest

CLI = Path(__file__).resolve().parent / "build/turbofire"


class CliTest(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.db = Path(temp.name) / "processes.sqlite3"

    def invoke(self, *args):
        return subprocess.run([CLI, *args], text=True, capture_output=True, check=True).stdout

    def actions(self, board, *args):
        return json.loads(self.invoke("actions", board, *args))

    def solve(self, board, *args):
        return json.loads(self.invoke("solve", board, "--db", self.db, *args))

    def rows(self):
        with sqlite3.connect(self.db) as conn:
            return sorted(conn.execute("SELECT pid,name,cores,flop FROM processes"))

    def test_config(self):
        config = self.db.with_name("game.conf")
        hand = self.db.with_name("hands one.csv")
        hand.write_text("hand,weight\nAA,1\nKK,0.25\n")
        config.write_text(
            "board = 2s7sJsQs\npot = 100\nstack = 200\nbets = none\n"
            "bets = river: 0.33, allin\np2-bets = river:0.52\nraises = allin\n"
            "path = 0, 0, 3d\ncores = 2\niterations = 2\nmode = full\n"
            "view = true\nexploitability = true\ndb = processes.sqlite3\n"
            "p1-range = hands one.csv\np2-range = hands one.csv\n")
        args = ["2s7sJsQs", "--pot", "100", "--stack", "200", "--bets", "none",
                "--bets", "river:0.33,allin", "--p2-bets", "river:0.52",
                "--raises", "allin", "--path", "0,0,3d"]
        self.assertEqual(self.actions("--config", config), self.actions(*args))
        self.assertFalse(self.db.exists())
        self.invoke("init", "--config", config)
        self.assertTrue(self.db.exists())
        self.assertEqual(self.invoke("status", "--config", config),
                         self.invoke("status", "--db", self.db))
        result = json.loads(self.invoke("solve", "--config", config))
        self.assertEqual(result, self.solve(*args, "--p1-range", hand, "--p2-range", hand,
                                            "--cores", "2", "--iterations", "2", "--mode",
                                            "full", "--view", "--exploitability"))

    def test_config_overrides(self):
        config = Path(__file__).with_name("turbofire.conf")
        board = "AsKdQh3d2d"
        result = self.solve(board, "--iterations", "3", "--bets", "0.5", "--config", config,
                            "--pot", "120", "--view")
        self.assertEqual(result, self.solve(board, "--pot", "120", "--stack", "8000",
                                            "--iterations", "3", "--bets", "0.5", "--view"))
        config = self.db.with_name("options.conf")
        config.write_text("tree = true\ndb = unused.db\n")
        self.assertIn("node", self.solve(board, "--no-tree", "--config", config))
        self.assertFalse(config.with_name("unused.db").exists())

    def test_invalid_config(self):
        config = self.db.with_name("invalid.conf")
        with self.assertRaises(subprocess.CalledProcessError):
            self.invoke("solve", "--config", config)
        for setting in ["pot 5", "cores = 0", "board = AsAsKd", "raises = 1",
                        "bets = river:", "tree = yes", "unknown = 2", "name ="]:
            config.write_text("board = AsKdQh3d2d\n" + setting)
            with self.subTest(setting=setting), self.assertRaises(subprocess.CalledProcessError) as error:
                self.solve("AsKdQh3d2d", "--config", config)
            self.assertIn(f"{config}:2:", error.exception.stderr)
        self.assertFalse(self.db.exists())

    def test_actions(self):
        def amounts(*args):
            node = self.actions("AsKdQh", "--pot", "100", "--stack", "200", *args)
            return [a["chips"] for a in node["actions"]]

        args = ["--bets", "0.33,1,allin", "--p2-bets", "flop:0.52", "--p1-bets", "turn:none"]
        self.assertEqual(amounts(*args), [0, 33, 100, 200])
        self.assertEqual(amounts(*args, "--path", "0"), [0, 52])
        self.assertEqual(amounts("--p1-bets", "none", "--path", "0"), [0, 50])
        self.assertEqual(amounts("--p2-bets", "none"), [0, 50])
        self.assertEqual(amounts(*args, "--path", "1", "--raises", "2.5,allin"), [33, 0, 82, 200])
        self.assertEqual(amounts(*args, "--path", "1", "--raise-cap", "flop:1"), [33, 0])
        self.assertEqual(amounts(*args, "--path", "0,0,3d"), [0])
        self.assertEqual(amounts("--bets", "1,allin", "--p2-stack", "10"), [0, 10])
        self.assertFalse(self.db.exists())

    def test_strategy(self):
        board = "2s7sJsQs"
        args = ["--iterations", "2", "--bets", "none", "--p1-bets", "river:0.5,allin",
                "--path", "0,0,3d", "--exploitability", "--view"]
        serial = self.solve(board, *args, "--cores", "1")
        parallel = self.solve(board, *args, "--cores", "2")
        self.assertEqual(serial["node"], parallel["node"])
        self.assertEqual(serial["hero_ev"], parallel["hero_ev"])
        self.assertEqual(serial["exploitability_pct"], parallel["exploitability_pct"])
        self.assertGreaterEqual(serial["exploitability_pct"], 0)
        self.assertEqual(len(serial["node"]["ranges"][0]), 169)
        actions = serial["node"]["actions"]
        self.assertEqual([a["chips"] for a in actions], [0, 20, 80])
        self.assertAlmostEqual(sum(a["frequency"] for a in actions), 1)
        river = self.solve(board + "3d", "--cores", "4", "--tree", "--bets", "none")
        self.assertEqual(river["cores"], 1)
        self.assertEqual(river["tree"]["actions"][0]["label"], "Check")
        self.assertEqual(self.rows(), [])

    def test_flop(self):
        hand = self.db.with_name("range.csv")
        hand.write_text("hand,weight\nAA,1\nKK,0.25\n")
        result = self.solve("2s7sJs", "--p1-range", hand, "--p2-range", hand, "--cores", "2",
                            "--raise-cap", "0", "--path", "0,0,Ac,0,0,3d")
        self.assertTrue(math.isfinite(result["hero_ev"]))
        self.assertEqual(result["node"]["pot"], 40)
        self.assertEqual(result["node"]["stacks"], [80, 80])
        self.assertEqual(result["cores"], 2)
        self.assertEqual(self.rows(), [])

    def test_invalid(self):
        for args in [("AsAsQh",), ("AsKdQh", "--path", "0,0,As"), ("AsKdQh", "--path", "4"),
                     ("AsKdQh", "--bets", "0.3,"), ("AsKdQh", "--raises", "1"),
                     ("AsKdQh", "--bets", "nan"), ("AsKdQh", "--cores", "0")]:
            with self.subTest(args=args), self.assertRaises(subprocess.CalledProcessError):
                self.solve(*args)
        self.assertFalse(self.db.exists())

    def test_concurrent_processes(self):
        self.invoke("init", "--db", self.db)
        def start(board, name, cores):
            proc = subprocess.Popen([CLI, "solve", board, "--iterations", "1000000", "--db", self.db,
                                     "--name", name, "--cores", str(cores)], stderr=subprocess.PIPE)
            self.addCleanup(proc.stderr.close)
            self.addCleanup(proc.wait)
            self.addCleanup(proc.kill)
            return proc

        a = start("AsKdQh3d", "worker's job", 2)
        b = start("AcKsQd", "second", 1)
        expected = sorted([(a.pid, "worker's job", 2, "AsKdQh"), (b.pid, "second", 1, "AcKsQd")])
        deadline = time.monotonic() + 20
        while self.rows() != expected and time.monotonic() < deadline:
            for process in (a, b):
                if process.poll() is not None:
                    self.fail(process.stderr.read())
            time.sleep(0.02)
        self.assertEqual(self.rows(), expected)
        self.assertIn("worker's job", self.invoke("status", "--db", self.db))
        a.terminate()
        self.assertEqual(a.wait(timeout=15), 128 + signal.SIGTERM)
        self.assertEqual(self.rows(), [(b.pid, "second", 1, "AcKsQd")])
        b.kill()
        b.wait(timeout=15)
        self.assertNotIn("second", self.invoke("status", "--db", self.db))
        self.assertEqual(self.rows(), [])


if __name__ == "__main__":
    unittest.main()
