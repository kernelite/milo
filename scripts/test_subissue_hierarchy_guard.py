#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

"""Unit tests for scripts/subissue_hierarchy_guard.py."""

from __future__ import annotations

import os
import sys
import unittest
from unittest.mock import patch

sys.path.insert(0, os.path.dirname(__file__))
import subissue_hierarchy_guard as guard  # noqa: E402


class SubissueHierarchyGuardTest(unittest.TestCase):
    def test_extract_issue_number_from_branch(self) -> None:
        self.assertEqual(guard.extract_issue_number_from_branch("145-add-foo"), 145)
        self.assertEqual(guard.extract_issue_number_from_branch("feat/145-add-foo"), 145)
        self.assertEqual(guard.extract_issue_number_from_branch("fix/362_guard"), 362)
        self.assertIsNone(guard.extract_issue_number_from_branch("main"))
        self.assertIsNone(guard.extract_issue_number_from_branch("master"))
        self.assertIsNone(guard.extract_issue_number_from_branch("develop"))
        self.assertIsNone(guard.extract_issue_number_from_branch("no-issue-here"))

    def test_extract_issue_number_from_text(self) -> None:
        self.assertEqual(guard.extract_issue_number_from_text("Closes #284"), 284)
        self.assertEqual(guard.extract_issue_number_from_text("Work for #362"), 362)
        self.assertIsNone(guard.extract_issue_number_from_text("No issue ref"))

    def test_graphql_query_has_8_parent_levels(self) -> None:
        q = guard.build_ancestor_graphql_query(8)
        self.assertEqual(q.count("parent {"), 8)
        self.assertIn("issueType { name }", q)

    def test_collect_ancestors_and_epic_fallback(self) -> None:
        tree = {
            "number": 300,
            "title": "Subissue",
            "parent": {
                "number": 284,
                "title": "Phase 6",
                "url": "https://example/284",
                "issueType": {"name": "Feature"},
                "labels": {"nodes": []},
                "parent": {
                    "number": 265,
                    "title": "Linux ABI",
                    "url": "https://example/265",
                    "issueType": None,
                    "labels": {"nodes": [{"name": "epic"}]},
                    "parent": None,
                },
            },
        }
        ancestors = guard.collect_ancestors(tree)
        self.assertEqual(len(ancestors), 2)
        self.assertEqual(guard.format_ancestor_chain(ancestors), "#284 [Feature] -> #265 [Epic]")

    def test_upsert_comment_skips_unchanged(self) -> None:
        marker = "<!-- subissue-hierarchy-guard: pr-10:issue-300 -->"
        body = "Hello"
        calls = []

        def fake_api(args, input_data=None):
            calls.append(args)
            if len(calls) == 1:
                return [{"id": 99, "body": f"{marker}\n{body}"}]
            return {}

        with patch.object(guard, "gh_api_json", side_effect=fake_api):
            status = guard.upsert_issue_comment("owner", "repo", 10, marker, body)
        self.assertEqual(status, "unchanged")
        self.assertEqual(len(calls), 1)

    def test_pr_mismatch_posts_warning(self) -> None:
        issue_tree = {
            "number": 300,
            "parent": {
                "number": 284,
                "title": "Parent",
                "url": "",
                "issueType": {"name": "Feature"},
                "labels": {"nodes": []},
                "parent": {
                    "number": 265,
                    "title": "Epic",
                    "url": "",
                    "issueType": {"name": "Epic"},
                    "labels": {"nodes": []},
                    "parent": None,
                },
            },
        }
        open_prs = [
            {"number": 500, "title": "Parent PR", "body": "", "head": {"ref": "284-parent"}}
        ]
        event = {
            "pull_request": {
                "number": 501,
                "title": "Sub PR",
                "body": "",
                "head": {"ref": "300-sub"},
                "base": {"ref": "265-epic"},
            }
        }
        posted = []

        def fake_api(args, input_data=None):
            if args[0] == "graphql":
                return {"data": {"repository": {"issue": issue_tree}}}
            if args[0].startswith("repos/o/r/pulls"):
                return open_prs
            if args[0].startswith("repos/o/r/issues/501/comments"):
                return []
            if args[0] == "--method" and args[1] == "POST":
                posted.append(args)
                return {"id": 1}
            return {}

        with patch.object(guard, "gh_api_json", side_effect=fake_api):
            rc = guard.run_guard("pull_request", event, "o/r")
        self.assertEqual(rc, 0)
        self.assertEqual(len(posted), 1)


if __name__ == "__main__":
    unittest.main()
