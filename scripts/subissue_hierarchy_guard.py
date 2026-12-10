#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

"""Sub-issue hierarchy guard for branch creation, push, and PR target checks."""

from __future__ import annotations

import json
import os
import re
import subprocess
import sys
from typing import Any, Dict, List, Optional, Tuple

IGNORED_BRANCHES = {"main", "master", "develop"}
MAX_ANCESTOR_DEPTH = 8


def extract_issue_number_from_branch(branch: str) -> Optional[int]:
    """Extract an issue number from branch names like '145-...' or 'feat/145-...'."""
    if not branch or branch in IGNORED_BRANCHES:
        return None
    for pattern in (
        r"^(\d+)(?:[-_/]|$)",
        r"/(\d+)(?:[-_/]|$)",
    ):
        match = re.search(pattern, branch)
        if match:
            return int(match.group(1))
    return None


def extract_issue_number_from_text(text: str) -> Optional[int]:
    """Extract an issue number from PR title/body text (e.g. 'Closes #145' or '#145')."""
    if not text:
        return None
    match = re.search(
        r"(?:close[sd]?|fix(?:e[sd])?|resolve[sd]?|ref(?:erences?)?)?\s*#(\d+)\b",
        text,
        re.IGNORECASE,
    )
    if match:
        return int(match.group(1))
    return None


def build_ancestor_graphql_query(depth: int = MAX_ANCESTOR_DEPTH) -> str:
    """Build a single GraphQL query walking up to `depth` parent issue levels."""
    fields = (
        "number\n"
        "title\n"
        "url\n"
        "issueType { name }\n"
        "labels(first: 20) { nodes { name } }"
    )
    inner = fields
    for _ in range(depth):
        indented = "\n".join(f"  {line}" for line in inner.splitlines())
        inner = f"{fields}\nparent {{\n{indented}\n}}"

    indented_root = "\n".join(f"      {line}" for line in inner.splitlines())
    return (
        "query($owner: String!, $repo: String!, $number: Int!) {\n"
        "  repository(owner: $owner, name: $repo) {\n"
        "    issue(number: $number) {\n"
        f"{indented_root}\n"
        "    }\n"
        "  }\n"
        "}"
    )


def resolve_issue_type(node: Dict[str, Any]) -> Optional[str]:
    """Return issueType.name or fall back to 'Epic' if an 'epic' label is present."""
    issue_type = node.get("issueType")
    if isinstance(issue_type, dict):
        name = issue_type.get("name")
        if isinstance(name, str) and name.strip():
            return name.strip()

    labels = ((node.get("labels") or {}).get("nodes")) or []
    for label in labels:
        if isinstance(label, dict):
            lname = str(label.get("name") or "").strip()
            if lname.lower() == "epic":
                return "Epic"
    return None


def collect_ancestors(issue_node: Optional[Dict[str, Any]]) -> List[Dict[str, Any]]:
    """Collect parent chain [immediate_parent, ..., root_ancestor] from GraphQL node."""
    ancestors: List[Dict[str, Any]] = []
    cur = issue_node.get("parent") if isinstance(issue_node, dict) else None
    seen = set()
    while isinstance(cur, dict) and len(ancestors) < MAX_ANCESTOR_DEPTH:
        num = cur.get("number")
        if not isinstance(num, int) or num in seen:
            break
        seen.add(num)
        ancestors.append(
            {
                "number": num,
                "title": cur.get("title") or "",
                "url": cur.get("url") or "",
                "type": resolve_issue_type(cur),
            }
        )
        cur = cur.get("parent")
    return ancestors


def format_ancestor_chain(ancestors: List[Dict[str, Any]]) -> str:
    """Format ancestor chain like '#123 [Feature] -> #100 [Epic]'."""
    parts: List[str] = []
    for anc in ancestors:
        tag = f" [{anc['type']}]" if anc.get("type") else ""
        parts.append(f"#{anc['number']}{tag}")
    return " -> ".join(parts)


def find_open_pr_for_issue(
    open_prs: List[Dict[str, Any]], issue_number: int
) -> Optional[Dict[str, Any]]:
    """Find an open PR whose head branch or body/title references `issue_number`."""
    for pr in open_prs:
        head_ref = ((pr.get("head") or {}).get("ref")) or ""
        if extract_issue_number_from_branch(head_ref) == issue_number:
            return pr
    for pr in open_prs:
        title = pr.get("title") or ""
        body = pr.get("body") or ""
        if extract_issue_number_from_text(f"{title}\n{body}") == issue_number:
            return pr
    return None


def gh_api_json(args: List[str], input_data: Optional[str] = None) -> Any:
    """Invoke `gh api` and parse JSON output."""
    cmd = ["gh", "api", *args]
    res = subprocess.run(
        cmd,
        input=input_data,
        text=True,
        capture_output=True,
        check=False,
    )
    if res.returncode != 0:
        raise RuntimeError(f"gh api {' '.join(args)} failed: {res.stderr.strip()}")
    return json.loads(res.stdout) if res.stdout.strip() else None


def upsert_issue_comment(
    owner: str, repo: str, issue_number: int, marker: str, body: str
) -> str:
    """Create or update a marker-tagged comment on `issue_number`, skipping if unchanged."""
    full_body = f"{marker}\n{body}".strip()
    comments = gh_api_json(
        [f"repos/{owner}/{repo}/issues/{issue_number}/comments?per_page=100"]
    )
    if isinstance(comments, list):
        for comment in comments:
            existing_body = (comment.get("body") or "").strip()
            if marker in existing_body:
                if existing_body == full_body:
                    return "unchanged"
                comment_id = comment["id"]
                gh_api_json(
                    [
                        "--method",
                        "PATCH",
                        f"repos/{owner}/{repo}/issues/comments/{comment_id}",
                        "-f",
                        f"body={full_body}",
                    ]
                )
                return "updated"

    gh_api_json(
        [
            "--method",
            "POST",
            f"repos/{owner}/{repo}/issues/{issue_number}/comments",
            "-f",
            f"body={full_body}",
        ]
    )
    return "created"


def build_branch_comment_body(
    branch: str,
    issue_number: int,
    ancestors: List[Dict[str, Any]],
    parent_pr: Optional[Dict[str, Any]],
) -> str:
    """Format the heads-up comment posted on a sub-issue when a branch is created/pushed."""
    chain = format_ancestor_chain(ancestors)
    epics = [a for a in ancestors if (a.get("type") or "").lower() == "epic"]
    lines = [
        f"### Sub-issue Hierarchy Heads-up (`{branch}`)",
        "",
        f"Branch `{branch}` references sub-issue **#{issue_number}**.",
        f"- **Ancestor chain:** {chain}",
    ]
    if epics:
        epic_list = ", ".join(f"**#{e['number']}**" for e in epics)
        lines.append(f"- **Ancestor Epic(s):** {epic_list}")
    if parent_pr is not None:
        parent_head = ((parent_pr.get("head") or {}).get("ref")) or ""
        lines.append(
            f"- **Active parent PR:** #{parent_pr['number']} on `{parent_head}` "
            f"(consider targeting `{parent_head}` when opening the PR for #{issue_number})."
        )
    else:
        parent = ancestors[0]
        lines.append(
            f"- **Parent issue:** #{parent['number']} ({parent['title']}) has no open PR yet."
        )
    return "\n".join(lines)


def build_pr_warning_body(
    pr_number: int,
    base_ref: str,
    issue_number: int,
    ancestors: List[Dict[str, Any]],
    parent_pr: Dict[str, Any],
) -> str:
    """Format the non-blocking PR target-branch warning comment."""
    chain = format_ancestor_chain(ancestors)
    parent = ancestors[0]
    parent_head = ((parent_pr.get("head") or {}).get("ref")) or ""
    epics = [a for a in ancestors if (a.get("type") or "").lower() == "epic"]
    lines = [
        "### ⚠️ Sub-issue PR Base Branch Check (Non-blocking)",
        "",
        f"PR **#{pr_number}** (for sub-issue **#{issue_number}**) currently targets `{base_ref}`, "
        f"but immediate parent issue **#{parent['number']}** has an open PR **#{parent_pr['number']}** "
        f"on branch `{parent_head}`.",
        "",
        f"- **Ancestor chain:** {chain}",
    ]
    if epics:
        epic_list = ", ".join(f"#{e['number']}" for e in epics)
        lines.append(f"- **Ancestor Epic(s):** {epic_list}")
    lines.extend(
        [
            "",
            f"If this sub-issue is meant to land into its parent feature branch first, "
            f"change the PR base branch to `{parent_head}`. "
            "If targeting `" + base_ref + "` is intentional, you can safely ignore this notice.",
        ]
    )
    return "\n".join(lines)


def build_pr_resolved_body(
    pr_number: int,
    base_ref: str,
    issue_number: int,
    ancestors: List[Dict[str, Any]],
    parent_pr: Dict[str, Any],
) -> str:
    """Format the resolved comment when an existing warned PR now targets the parent branch."""
    chain = format_ancestor_chain(ancestors)
    return "\n".join(
        [
            "### ✅ Sub-issue PR Base Branch Check",
            "",
            f"PR **#{pr_number}** (for sub-issue **#{issue_number}**) targets `{base_ref}`, "
            f"matching parent PR **#{parent_pr['number']}**.",
            f"- **Ancestor chain:** {chain}",
        ]
    )


def fetch_issue_with_ancestors(
    owner: str, repo: str, issue_number: int
) -> Optional[Dict[str, Any]]:
    """Query issue and up to 8 ancestor levels in a single GraphQL request."""
    query = build_ancestor_graphql_query(MAX_ANCESTOR_DEPTH)
    resp = gh_api_json(
        [
            "graphql",
            "-f",
            f"query={query}",
            "-F",
            f"owner={owner}",
            "-F",
            f"repo={repo}",
            "-F",
            f"number={issue_number}",
        ]
    )
    return (((resp or {}).get("data") or {}).get("repository") or {}).get("issue")


def run_guard(event_name: str, event: Dict[str, Any], repo_full: str) -> int:
    """Main guard entrypoint for create, push, and pull_request events."""
    if "/" not in repo_full:
        print(f"[hierarchy-guard] Invalid repository '{repo_full}', skipping.")
        return 0
    owner, repo = repo_full.split("/", 1)

    if event_name in ("create", "push"):
        if event_name == "create" and event.get("ref_type") != "branch":
            return 0
        branch = os.environ.get("GITHUB_REF_NAME") or ""
        if not branch:
            ref = event.get("ref") or ""
            branch = ref.removeprefix("refs/heads/")
        if not branch or branch in IGNORED_BRANCHES:
            return 0

        issue_number = extract_issue_number_from_branch(branch)
        if issue_number is None:
            print(f"[hierarchy-guard] No issue number in branch '{branch}', skipping.")
            return 0

        issue_node = fetch_issue_with_ancestors(owner, repo, issue_number)
        ancestors = collect_ancestors(issue_node)
        if not ancestors:
            print(f"[hierarchy-guard] Issue #{issue_number} has no parent issue, skipping.")
            return 0

        open_prs = gh_api_json([f"repos/{owner}/{repo}/pulls?state=open&per_page=100"]) or []
        parent_pr = find_open_pr_for_issue(open_prs, ancestors[0]["number"])
        marker = f"<!-- subissue-hierarchy-guard: branch-{branch}:issue-{issue_number} -->"
        body = build_branch_comment_body(branch, issue_number, ancestors, parent_pr)
        status = upsert_issue_comment(owner, repo, issue_number, marker, body)
        print(f"[hierarchy-guard] Branch '{branch}' -> issue #{issue_number} comment {status}.")
        return 0

    if event_name == "pull_request":
        pr = event.get("pull_request") or {}
        pr_number = pr.get("number")
        head_ref = ((pr.get("head") or {}).get("ref")) or ""
        base_ref = ((pr.get("base") or {}).get("ref")) or ""
        if not pr_number or not head_ref:
            return 0

        issue_number = extract_issue_number_from_branch(head_ref)
        if issue_number is None:
            issue_number = extract_issue_number_from_text(
                f"{pr.get('title') or ''}\n{pr.get('body') or ''}"
            )
        if issue_number is None:
            print(f"[hierarchy-guard] No issue number for PR #{pr_number}, skipping.")
            return 0

        issue_node = fetch_issue_with_ancestors(owner, repo, issue_number)
        ancestors = collect_ancestors(issue_node)
        if not ancestors:
            print(f"[hierarchy-guard] Issue #{issue_number} has no parent issue, skipping.")
            return 0

        open_prs = gh_api_json([f"repos/{owner}/{repo}/pulls?state=open&per_page=100"]) or []
        parent_pr = find_open_pr_for_issue(open_prs, ancestors[0]["number"])
        if parent_pr is None:
            print(
                f"[hierarchy-guard] Parent #{ancestors[0]['number']} has no open PR, skipping."
            )
            return 0

        parent_head = ((parent_pr.get("head") or {}).get("ref")) or ""
        marker = f"<!-- subissue-hierarchy-guard: pr-{pr_number}:issue-{issue_number} -->"
        if parent_head and base_ref != parent_head:
            body = build_pr_warning_body(pr_number, base_ref, issue_number, ancestors, parent_pr)
            status = upsert_issue_comment(owner, repo, pr_number, marker, body)
            print(f"[hierarchy-guard] PR #{pr_number} mismatch warning {status}.")
        else:
            existing_comments = (
                gh_api_json([f"repos/{owner}/{repo}/issues/{pr_number}/comments?per_page=100"])
                or []
            )
            if any(marker in (c.get("body") or "") for c in existing_comments):
                body = build_pr_resolved_body(
                    pr_number, base_ref, issue_number, ancestors, parent_pr
                )
                status = upsert_issue_comment(owner, repo, pr_number, marker, body)
                print(f"[hierarchy-guard] PR #{pr_number} resolved update {status}.")
        return 0

    return 0


def main() -> int:
    event_name = os.environ.get("GITHUB_EVENT_NAME", "")
    event_path = os.environ.get("GITHUB_EVENT_PATH", "")
    repo_full = os.environ.get("GITHUB_REPOSITORY", "")
    if not event_path or not os.path.isfile(event_path):
        print("[hierarchy-guard] Missing GITHUB_EVENT_PATH, skipping.", file=sys.stderr)
        return 0
    with open(event_path, encoding="utf-8") as f:
        event = json.load(f)
    try:
        return run_guard(event_name, event, repo_full)
    except Exception as exc:  # pragma: no cover - non-blocking guard
        print(f"[hierarchy-guard] Non-fatal error: {exc}", file=sys.stderr)
        return 0


if __name__ == "__main__":
    sys.exit(main())
