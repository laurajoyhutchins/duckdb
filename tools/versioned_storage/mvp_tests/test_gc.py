"""GC must protect live graph roots, working data and interrupted replacements."""
import os
from pathlib import Path
import subprocess
import sys

from harness import RepositoryCase, SQLError, sql


class GarbageCollection(RepositoryCase):
    def orphan(self, name, value):
        self.call("vcs_branch", name)
        self.call("vcs_checkout", name)
        self.q(f"INSERT INTO repo.main.items VALUES ({value},'orphan')")
        commit = self.commit(name)
        self.call("vcs_checkout", "main")
        self.call("vcs_branch_delete", name)
        return commit

    def inventory(self):
        rows = self.q("SELECT object_id,object_type,size_bytes FROM vcs_objects() ORDER BY 1")
        self.assertEqual(len(rows), len({row[0] for row in rows}))
        for object_id, kind, size in rows:
            self.assertRegex(object_id, r"^[0-9a-f]{64}$")
            self.assertTrue(kind)
            self.assertGreater(int(size), 0)
        return {row[0] for row in rows}

    def plan(self):
        rows = self.q("SELECT object_id,reachable,reason FROM vcs_gc_plan() ORDER BY 1")
        self.assertEqual(len(rows), len({row[0] for row in rows}))
        self.assertEqual({row[0] for row in rows}, self.inventory())
        for _, reachable, reason in rows:
            self.assertIn(reachable, ("true","false"))
            self.assertTrue(reason)
        return {row[0] for row in rows if row[1] == "true"}, {row[0] for row in rows if row[1] == "false"}

    def test_dry_run_then_compact_exact_unreachable_set(self):
        base = self.items()
        self.call("vcs_branch", "retained")
        self.call("vcs_checkout", "retained")
        self.q("INSERT INTO repo.main.items VALUES (6,'retained')")
        retained = self.commit("retained")
        self.call("vcs_checkout", "main")
        orphan = self.orphan("discard", 9)
        self.q("INSERT INTO repo.main.items VALUES (3,'main')")
        main = self.commit("main")
        before_bytes = self.path.read_bytes()
        before = self.inventory()
        live, dead = self.plan()
        self.assertTrue({base, retained, main} <= live)
        self.assertIn(orphan, dead)
        self.call("vcs_gc", "dry-run")
        self.assertEqual(self.path.read_bytes(), before_bytes)
        self.assertEqual(self.inventory(), before)
        self.assertEqual(self.plan(), (live, dead))
        self.call("vcs_gc", "compact")
        self.assertEqual(self.inventory(), live)
        self.assertLess(self.path.stat().st_size, len(before_bytes))
        self.reopen()
        self.assertEqual(self.head(), main)
        self.assertEqual(self.rows(), [("1","a"),("2","b"),("3","main")])
        self.call("vcs_attach", retained, "retained_history")
        self.assertEqual(self.rows("retained_history"), [("1","a"),("2","b"),("6","retained")])
        self.call("vcs_attach", base, "old")
        self.assertEqual(self.rows("old"), [("1","a"),("2","b")])
        with self.assertRaisesRegex(SQLError, "(?i)unknown|missing|not found|commit"):
            self.call("vcs_attach", orphan, "removed")
        self.assertEqual(self.inventory(), live)
        self.assertEqual(self.plan()[1], set())

    def test_persistent_pin_protects_unreferenced_commit_until_unpinned(self):
        base = self.items()
        orphan = self.orphan("pinned", 7)
        self.call("vcs_pin", orphan)
        self.reopen()
        live, dead = self.plan()
        self.assertIn(orphan, live)
        self.assertIn(base, live)
        self.assertNotIn(orphan, dead)
        self.call("vcs_gc", "compact")
        self.call("vcs_attach", orphan, "pinned_history")
        self.assertEqual(self.rows("pinned_history"), [("1","a"),("2","b"),("7","orphan")])
        self.q("DETACH pinned_history")
        self.call("vcs_unpin", orphan)
        self.reopen()
        self.assertIn(orphan, self.plan()[1])
        self.call("vcs_gc", "compact")
        self.assertNotIn(orphan, self.inventory())
        self.assertEqual(self.head(), base)

    def test_active_historical_attachment_is_root_or_compaction_is_busy(self):
        base = self.items()
        orphan = self.orphan("attached", 8)
        self.call("vcs_attach", orphan, "active")
        try:
            self.call("vcs_gc", "compact")
        except SQLError as error:
            self.assertRegex(str(error), "(?i)busy|pinned|active|lock|reader")
        self.assertIn(orphan, self.inventory())
        self.assertEqual(self.rows("active"), [("1","a"),("2","b"),("8","orphan")])
        self.assertEqual(self.head(), base)
        self.q("DETACH active")
        self.assertIn(orphan, self.plan()[1])
        self.call("vcs_gc", "compact")
        self.assertNotIn(orphan, self.inventory())

    def test_dirty_and_staged_working_generations_survive_gc(self):
        base = self.items()
        self.orphan("discard", 8)
        self.q("CREATE TABLE repo.main.other(id INTEGER)")
        self.q("INSERT INTO repo.main.other VALUES (99)")
        self.call("vcs_add", "other")
        self.q("UPDATE repo.main.items SET val='dirty' WHERE id=1")
        try:
            self.call("vcs_gc", "compact")
        except SQLError as error:
            self.assertRegex(str(error), "(?i)dirty|working|staged|busy|lock")
        self.reopen()
        self.assertEqual(self.head(), base)
        self.assertEqual(self.rows(), [("1","dirty"),("2","b")])
        self.assertEqual(self.rows(table="other"), [("99",)])
        self.call("vcs_commit", "staged")
        tip = self.head()
        self.call("vcs_attach", tip, "staged")
        self.assertEqual(self.rows("staged", "other"), [("99",)])
        self.assertEqual(self.rows("staged"), [("1","a"),("2","b")])
        self.assertEqual(self.rows(), [("1","dirty"),("2","b")])

    def test_remote_tracking_root_is_reachable_without_local_branch(self):
        base = self.items()
        source = self.path
        destination = Path(self.tmp.name) / "clone"
        self.engine.close()
        self.engine = self.new_engine()
        self.call("vcs_clone", source, destination)
        self.engine.close()
        self.engine = self.new_engine()
        self.call("vcs_open", source)
        self.q("INSERT INTO repo.main.items VALUES (3,'remote')")
        remote = self.commit("remote")
        self.engine.close()
        self.engine = self.new_engine()
        self.call("vcs_open", destination)
        self.path = destination
        self.call("vcs_fetch", "origin")
        self.assertEqual(self.head(), base)
        self.assertIn(remote, self.plan()[0])
        self.call("vcs_gc", "compact")
        self.reopen()
        self.assertIn(remote, self.inventory())
        self.call("vcs_attach", "origin/main", "remote")
        self.assertEqual(self.rows("remote"), [("1","a"),("2","b"),("3","remote")])

    def test_crash_compaction_boundaries_and_retry(self):
        base = self.items()
        orphan = self.orphan("discard", 8)
        self.q("INSERT INTO repo.main.items VALUES (3,'main')")
        main = self.commit("main")
        live, dead = self.plan()
        self.assertIn(orphan, dead)
        self.engine.close()
        worker = """
import sys
from harness import Engine, sql
e = Engine()
e.execute('CALL vcs_open(' + sql(sys.argv[1]) + ')')
e.execute("CALL vcs_test_fault('gc'," + sql(sys.argv[2]) + ",'exit86')")
e.execute("CALL vcs_gc('compact')")
sys.exit(92)
"""
        # Run on independent byte-identical copies so each transition starts
        # with actual garbage; copy only the cleanly closed archive.
        for phase in ("copying", "candidate-synced", "before-replace",
                      "after-replace", "directory-synced"):
            with self.subTest(phase=phase):
                candidate = Path(self.tmp.name) / ("gc-" + phase)
                candidate.write_bytes(self.path.read_bytes())
                proc = subprocess.run([sys.executable, "-c", worker, str(candidate), phase],
                                      cwd=Path(__file__).parent, timeout=40,
                                      capture_output=True, text=True, env=os.environ.copy())
                self.assertEqual(proc.returncode, 86, proc.stderr)
                engine = self.new_engine()
                old_engine = self.engine
                self.engine = engine
                try:
                    self.call("vcs_open", candidate)
                    self.assertEqual(self.head(), main)
                    self.assertEqual(self.rows(), [("1","a"),("2","b"),("3","main")])
                    self.assertTrue(live <= self.inventory() <= live | dead)
                    self.call("vcs_attach", base, "old")
                    self.assertEqual(self.rows("old"), [("1","a"),("2","b")])
                    self.q("DETACH old")
                    self.call("vcs_gc", "compact")
                    self.assertEqual(self.inventory(), live)
                    self.assertEqual(self.head(), main)
                finally:
                    engine.close()
                    self.engine = old_engine
