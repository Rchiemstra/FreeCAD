# SPDX-License-Identifier: LGPL-2.1-or-later
"""Which pull request events start the Linux Woodpecker pipeline, and where.

python3 -m pytest -q tests/architecture/test_ci_pr_triggers.py

Draft pull requests start no pipeline. Marking a pull request "Ready for
review" arrives as a pull_request_metadata event and runs the full pipeline on
the same head, so every step that runs for pull_request must run for it too.

Pull requests from cez/* branches (the Cezar workflow) skip ci.yml and run
ci-dell.yml, a generated copy that only the Dell B6G9WM3 agent takes.

Only ci.yml and ci-dell.yml run on every push. The sanitizer and Valgrind
workflows need the label full-ci ("Heavy checks" in ci.yml).
"""
from pathlib import Path
import subprocess
import sys
import unittest

import yaml

ROOT = Path(__file__).resolve().parents[2]
PR_TARGETS = ["FreeCAD-start", "fix/*", "chore/*", "integrate/*"]
NOT_DRAFT = 'CI_COMMIT_PULL_REQUEST_DRAFT != "true"'
READY_FOR_REVIEW = 'CI_PIPELINE_EVENT_REASON == "ready_for_review"'
CEZ = 'CI_COMMIT_SOURCE_BRANCH startsWith "cez/"'
NOT_CEZ = f"!({CEZ})"


def events(entry):
    event = entry.get("event", [])
    return [event] if isinstance(event, str) else list(event)


def load(name):
    return yaml.safe_load((ROOT / ".woodpecker" / name).read_text())


class LinuxPipelineTriggers(unittest.TestCase):
    def setUp(self):
        self.workflows = {name: load(name) for name in ("ci.yml", "ci-dell.yml")}

    def test_drafts_are_skipped_and_ready_for_review_runs(self):
        self.assertEqual(self.workflows["ci.yml"]["when"], [
            {"event": ["manual", "tag"]},
            {"event": "pull_request", "branch": PR_TARGETS,
             "evaluate": f"{NOT_DRAFT} && {NOT_CEZ}"},
            {"event": "pull_request_metadata", "branch": PR_TARGETS,
             "evaluate": f"{READY_FOR_REVIEW} && {NOT_CEZ}"},
        ])

    def test_cez_pull_requests_run_only_on_the_dell(self):
        dell = self.workflows["ci-dell.yml"]
        self.assertEqual(dell["when"], [
            {"event": "pull_request", "branch": PR_TARGETS,
             "evaluate": f"{NOT_DRAFT} && {CEZ}"},
            {"event": "pull_request_metadata", "branch": PR_TARGETS,
             "evaluate": f"{READY_FOR_REVIEW} && {CEZ}"},
        ])
        self.assertEqual(dell["labels"], {"backend": "docker", "host": "b6g9wm3"})
        self.assertEqual(self.workflows["ci.yml"]["labels"], {"backend": "docker"})

    def test_dell_workflow_is_generated_from_ci(self):
        result = subprocess.run([sys.executable, "ci/woodpecker/gen-ci-dell.py", "--check"],
                                cwd=ROOT, capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        ci, dell = self.workflows["ci.yml"], self.workflows["ci-dell.yml"]
        for key in set(ci) | set(dell):
            if key not in ("when", "labels"):
                self.assertEqual(ci.get(key), dell.get(key), key)

    def test_main_is_not_a_pull_request_target(self):
        for name, workflow in self.workflows.items():
            for entry in workflow["when"]:
                self.assertNotIn("main", entry.get("branch", []), name)

    def test_ready_for_review_runs_every_pull_request_step(self):
        for name, workflow in self.workflows.items():
            for step in workflow["steps"]:
                for entry in step.get("when", []):
                    if "pull_request" in events(entry):
                        self.assertIn("pull_request_metadata", events(entry),
                                      f"{name}: {step['name']}")


class HeavyCheckTriggers(unittest.TestCase):
    """The workflows that take hours run before a merge, not on every push."""

    FULL_CI = '("," + CI_COMMIT_PULL_REQUEST_LABELS + ",") contains ",full-ci,"'
    EVERY_PUSH = ("ci.yml", "ci-dell.yml", "block-main.yml")

    def setUp(self):
        self.workflows = {path.name: yaml.safe_load(path.read_text())
                          for path in sorted((ROOT / ".woodpecker").glob("*.yml"))}

    def pull_request_entries(self, name):
        return [entry for entry in self.workflows[name].get("when", [])
                if {"pull_request", "pull_request_metadata"} & set(events(entry))]

    def test_only_ci_runs_on_every_push(self):
        for name in ("ci.yml", "ci-dell.yml"):
            for entry in self.pull_request_entries(name):
                self.assertNotIn("CI_COMMIT_PULL_REQUEST_LABELS", entry.get("evaluate", ""), name)
        self.assertEqual(self.workflows["block-main.yml"]["when"],
                         [{"event": "pull_request", "branch": "main"}])
        heavy = 0
        for name in self.workflows:
            if name in self.EVERY_PUSH:
                continue
            for entry in self.pull_request_entries(name):
                with self.subTest(workflow=name, event=entry["event"]):
                    self.assertIn(self.FULL_CI, entry.get("evaluate", ""),
                                  "a new workflow on every push needs a decision in ci.yml")
                    heavy += 1
        self.assertGreaterEqual(heavy, 20)

    def test_workflows_start_together_with_their_dependencies(self):
        # A workflow whose dependency does not start for the same event waits
        # for an artifact that nobody builds.
        def crons(entries):
            names = set()
            for entry in entries:
                if "cron" in events(entry):
                    cron = entry.get("cron", [])
                    names.update([cron] if isinstance(cron, str) else cron)
            return names

        checked = 0
        for name, workflow in self.workflows.items():
            for dependency in workflow.get("depends_on", []):
                dep_when = self.workflows[f"{dependency}.yml"]["when"]
                with self.subTest(workflow=name, dependency=dependency):
                    for entry in workflow["when"]:
                        if "cron" not in events(entry):
                            self.assertIn(entry, dep_when)
                    self.assertLessEqual(crons(workflow["when"]), crons(dep_when))
                    checked += 1
        self.assertGreaterEqual(checked, 7)


if __name__ == "__main__":
    unittest.main()
