#!/usr/bin/env python3
import json
import os
import subprocess
import shlex
import shutil
import sys
import tempfile
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parent
TOOL = ROOT.parent.parent / "tools/scripts/prepush_claim_check.py"


class ClaimCheckTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = Path(self.tmp.name)
        self.stub = self.dir / "gh"
        # Honor the requested connection limits and cursors so truncating the
        # production query reproduces the real missing-claim failure.
        self.stub.write_text("""import json, os, re, sys
args = dict(arg.split('=', 1) for arg in sys.argv[1:] if '=' in arg)
query = args['query']
prs = json.load(open(os.environ['PULP_CLAIM_JSON'], encoding='utf-8'))
def page(items, connection, cursor):
    spec = re.search(connection + r'\\(([^)]*)\\)', query).group(1)
    count = re.search(r'(first|last):\\s*(\\d+)', spec)
    direction, size = count.group(1), int(count.group(2))
    start = int(args.get(cursor, '0'))
    if direction == 'last':
        start = max(0, len(items) - size)
    end = min(start + size, len(items))
    return {'nodes': items[start:end], 'pageInfo': {
        'hasNextPage': end < len(items), 'endCursor': str(end)}}
def pr_node(pr):
    return {'number': pr['number'], 'comments': page(
        [{'body': body} if isinstance(body, str) else
         dict({'body': body['body']}, **({'fullDatabaseId': str(body['id'])} if 'id' in body else {}),
              **({'createdAt': body['created']} if 'created' in body else {}))
         for body in pr['comments']], 'comments', 'commentsCursor')}
if 'pullRequests(' in query:
    connection = page(prs, 'pullRequests', 'prsCursor')
    connection['nodes'] = [pr_node(pr) for pr in connection['nodes']]
    result = {'pullRequests': connection}
else:
    pr = next(pr for pr in prs if pr['number'] == int(args['number']))
    result = {'pullRequest': pr_node(pr)}
print(json.dumps({'data': {'repository': result}}))
""", encoding="utf-8")

    def tearDown(self):
        self.tmp.cleanup()

    def run_check(self, comments, *, own=None, pr=True, prs=None, extra_env=None, cwd=None):
        if prs is None:
            prs = [{"number": 42, "comments": comments}] if pr else []
        data = self.dir / "response.json"
        data.write_text(json.dumps(prs), encoding="utf-8")
        env = os.environ.copy()
        env.pop("PULP_SKIP_CLAIM_CHECK", None)
        env.pop("PULP_REPAIR_CLAIM_ID", None)
        env.pop("SHIPYARD_CLAIM_OWNER", None)
        env.update(extra_env or {})
        env.update(PULP_CLAIM_CHECK_GH=shlex.join([sys.executable, str(self.stub)]),
                   PULP_CLAIM_JSON=str(data))
        command = [sys.executable, str(TOOL), "--repo", "OWNER/REPO", "--branch", "feature/test"]
        if own:
            command += ["--own-claim", own]
        return subprocess.run(command, env=env, text=True, encoding="utf-8", capture_output=True,
                              cwd=cwd or self.dir)

    # A session's own claim, proven by the record `shipyard claim post` writes in its
    # worktree's own config.worktree, with the same exact-match rule as Shipyard's fence.

    MINE = "repair-claim: lane-a until 2099-01-02T03:04:00Z"

    def git(self, cwd, *args):
        env = {k: v for k, v in os.environ.items() if not k.startswith("GIT_")}
        env.update(GIT_CONFIG_NOSYSTEM="1", GIT_CONFIG_GLOBAL=os.devnull)
        return subprocess.run(["git", "-c", "user.name=t", "-c", "user.email=t@t", *args], cwd=cwd,
                              env=env, check=True, capture_output=True, text=True, encoding="utf-8")

    def worktrees(self):
        main, lane = self.dir / "main", self.dir / "lane"
        main.mkdir()
        self.git(main, "init", "-q", "-b", "main")
        self.git(main, "commit", "-q", "--allow-empty", "-m", "x")
        self.git(main, "worktree", "add", "-q", str(lane), "-b", "lane")
        self.git(main, "config", "extensions.worktreeConfig", "true")
        return main, lane

    def record(self, cwd, pr=42, comment_id=10, owner="lane-a", repo="owner/repo", scope="--worktree"):
        self.git(cwd, "config", scope, f"shipyard.claim.{repo}#{pr}.record",
                 f"{owner} 2099-01-02T03:04:00Z {comment_id}")

    def test_a_worktree_record_naming_the_live_claim_allows_its_own_push(self):
        _, lane = self.worktrees()
        self.record(lane)
        result = self.run_check([{"id": 10, "body": self.MINE}], cwd=lane)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertNotIn("counts for nothing", result.stderr)
        # Without the record the same claim refuses.
        self.assertEqual(self.run_check([{"id": 10, "body": self.MINE}]).returncode, 1)

    def test_a_record_naming_another_comment_than_the_live_claim_refuses(self):
        _, lane = self.worktrees()
        self.record(lane)
        # Another session claimed under the same id: its comment, not ours.
        result = self.run_check([{"id": 10, "body": self.MINE}, {"id": 12, "body": self.MINE}], cwd=lane)
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertIn("names comment 10 by lane-a", result.stderr)

    def test_a_record_for_an_expired_released_or_taken_claim_refuses(self):
        _, lane = self.worktrees()
        self.record(lane)
        again = {"id": 12, "body": self.MINE}
        for comments in [
            [{"id": 10, "body": "repair-claim: lane-a until 2000-01-02T03:04:00Z"}, again],
            [{"id": 10, "body": self.MINE}, {"id": 11, "body": "repair-claim-released: lane-a"}, again],
            [{"id": 10, "body": self.MINE},
             {"id": 11, "body": "repair-claim-taken: lane-b from lane-a reason=idle"}],
            # Taken by ids outside Pulp's claim grammar, which `shipyard claim take` accepts.
            *[[{"id": 10, "body": self.MINE},
               {"id": 11, "body": f"repair-claim-taken: {taker} from lane-a reason=idle"}]
              for taker in ["team@m3", "lane:3", "a/b/c"]],
        ]:
            with self.subTest(comments=comments):
                result = self.run_check(comments, cwd=lane)
                self.assertEqual(result.returncode, 1, result.stderr)
                self.assertIn("counts for nothing", result.stderr)

    def test_a_take_moves_the_claim_to_its_new_owner(self):
        comments = [{"id": 10, "body": self.MINE},
                    {"id": 11, "body": "repair-claim-taken: lane-b from lane-a reason=idle"}]
        self.assertEqual(self.run_check(comments, own="lane-b").returncode, 0)
        result = self.run_check(comments, own="lane-a")
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertIn("live repair-claim lane-b", result.stderr)

    def test_a_hostile_claim_owner_is_inert_in_the_suggested_assignment(self):
        owner = "x;touch${IFS}/tmp/p"  # a take accepts any non-space run
        comments = [{"id": 10, "body": self.MINE},
                    {"id": 11, "body": f"repair-claim-taken: {owner} from lane-a reason=idle"}]
        result = self.run_check(comments, own="lane-a")
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertIn("PULP_REPAIR_CLAIM_ID=<claim-id> in the environment of the retry command", result.stderr)
        self.assertNotIn("PULP_REPAIR_CLAIM_ID=x;touch", result.stderr)

    def test_a_control_character_in_claim_owner_is_escaped_in_stderr(self):
        owner = "lane-\x1b[31mred"
        comments = [{"id": 10, "body": self.MINE},
                    {"id": 11, "body": f"repair-claim-taken: {owner} from lane-a reason=idle"}]
        result = self.run_check(comments, own="lane-a")
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertNotRegex(result.stderr.rstrip("\n"), r"[\x00-\x1f\x7f-\x9f]")
        self.assertIn("lane-\\x1b[31mred", result.stderr)
        self.assertIn("PULP_REPAIR_CLAIM_ID=<claim-id> in the environment of the retry command", result.stderr)

    def test_a_record_does_not_exempt_another_sessions_claim(self):
        _, lane = self.worktrees()
        self.record(lane)
        result = self.run_check([{"id": 10, "body": self.MINE},
                                 {"id": 11, "body": "repair-claim: lane-b until 2099-01-02T03:04Z"}], cwd=lane)
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertIn("live repair-claim lane-b", result.stderr)

    def test_a_record_for_another_pull_request_or_repository_refuses(self):
        for kwargs in [{"pr": 41}, {"repo": "owner/other"}]:
            with self.subTest(**kwargs):
                shutil.rmtree(self.dir / "main", ignore_errors=True)
                shutil.rmtree(self.dir / "lane", ignore_errors=True)
                _, lane = self.worktrees()
                self.record(lane, **kwargs)
                result = self.run_check([{"id": 10, "body": self.MINE}], cwd=lane)
                self.assertEqual(result.returncode, 1, result.stderr)
        # The branch's PR is #42; a record for #42 does not cover a claim on #41's branch.
        shutil.rmtree(self.dir / "main", ignore_errors=True)
        shutil.rmtree(self.dir / "lane", ignore_errors=True)
        _, lane = self.worktrees()
        self.record(lane)
        result = self.run_check([], prs=[{"number": 41, "comments": [{"id": 10, "body": self.MINE}]}], cwd=lane)
        self.assertEqual(result.returncode, 1, result.stderr)

    def test_a_record_stays_in_the_worktree_that_wrote_it(self):
        main, lane = self.worktrees()
        self.record(lane)
        claim = [{"id": 10, "body": self.MINE}]
        self.assertEqual(self.run_check(claim, cwd=lane).returncode, 0)
        self.assertEqual(self.run_check(claim, cwd=main).returncode, 1, "leaked into the main worktree")
        # A record in the clone's shared config is no worktree's own.
        self.record(main, scope="--local")
        self.assertEqual(self.run_check(claim, cwd=main).returncode, 1, "shared config counted")

    def test_a_fleet_lanes_own_claim_from_its_runner_passes(self):
        claim = ["repair-claim: repair-lane/repair-3 until 2099-01-02T03:04Z"]
        self.assertEqual(self.run_check(claim, extra_env={"SHIPYARD_CLAIM_OWNER": "repair-lane/repair-3"}).returncode, 0)
        # another lane's runner identity does not unlock it
        self.assertEqual(self.run_check(claim, extra_env={"SHIPYARD_CLAIM_OWNER": "repair-lane/repair"}).returncode, 1)

    def test_claim_on_second_pr_refuses(self):
        result = self.run_check([], prs=[
            {"number": 41, "comments": []},
            {"number": 42, "comments": ["repair-claim: lane-a until 2099-01-02T03:04Z"]}])
        self.assertEqual(result.returncode, 1, result.stderr)

    def test_claim_on_second_pr_page_refuses(self):
        prs = [{"number": n, "comments": []} for n in range(101)]
        prs[-1]["comments"] = ["repair-claim: lane-a until 2099-01-02T03:04Z"]
        result = self.run_check([], prs=prs)
        self.assertEqual(result.returncode, 1, result.stderr)

    def test_old_live_claim_survives_comment_pagination(self):
        result = self.run_check(["repair-claim: lane-a until 2099-01-02T03:04Z"] + ["noise"] * 205)
        self.assertEqual(result.returncode, 1, result.stderr)

    def test_claim_on_later_comment_page_refuses(self):
        result = self.run_check(["noise"] * 205 + ["repair-claim: lane-a until 2099-01-02T03:04Z"])
        self.assertEqual(result.returncode, 1, result.stderr)

    def test_release_on_later_comment_page_passes(self):
        result = self.run_check(["repair-claim: lane/a until 2099-01-02T03:04Z"] +
                                ["noise"] * 205 + ["repair-claim-released: lane/a"])
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertNotIn("could not read", result.stderr)

    def test_named_release_preserves_other_actor_claim(self):
        for first, second in [("lane-a", "graph-lead-claude"),
                              ("lane/a", "graph/lead-claude")]:
            for released, remaining in [(first, second), (second, first)]:
                with self.subTest(released=released):
                    result = self.run_check([
                        f"repair-claim: {first} until 2099-01-02T03:04Z",
                        f"repair-claim: {second} until 2099-01-02T03:04Z",
                        f"repair-claim-released: {released} (finished)",
                    ])
                    self.assertEqual(result.returncode, 1, result.stderr)
                    self.assertIn(f"live repair-claim {remaining}", result.stderr)
                    # The released ID really disappears; it is not just that
                    # both claims remain and still produce a refusal.
                    result = self.run_check([
                        f"repair-claim: {released} until 2099-01-02T03:04Z",
                        f"repair-claim-released: {released} (finished)",
                    ])
                    self.assertEqual(result.returncode, 0, result.stderr)

    def test_named_release_clears_an_owner_accepted_by_take(self):
        for owner in ["team@m3", "lane:3", "a/b/c"]:
            with self.subTest(owner=owner):
                result = self.run_check([
                    "repair-claim: lane-a until 2099-01-02T03:04Z",
                    f"repair-claim-taken: {owner} from lane-a reason=handoff",
                    f"repair-claim-released: {owner} (pushing now)",
                ])
                self.assertEqual(result.returncode, 0, result.stderr)
                result = self.run_check([
                    "repair-claim: lane-a until 2099-01-02T03:04Z",
                    "repair-claim: lane-b until 2099-01-02T03:04Z",
                    f"repair-claim-taken: {owner} from lane-a reason=handoff",
                    f"repair-claim-released: {owner} (pushing now)",
                ])
                self.assertEqual(result.returncode, 1, result.stderr)
                self.assertIn("live repair-claim lane-b", result.stderr)

    def test_malformed_named_release_preserves_claims(self):
        for release in ["(lane-a)", "lane/a/extra", "lane-a:"]:
            with self.subTest(release=release):
                result = self.run_check([
                    "repair-claim: lane-a until 2099-01-02T03:04Z",
                    f"repair-claim-released: {release}",
                ])
                self.assertEqual(result.returncode, 1, result.stderr)

    def test_malformed_timestamp_counts_as_live(self):
        result = self.run_check(["repair-claim: lane-a until 2099-XX-02T03:04Z"])
        self.assertEqual(result.returncode, 1, result.stderr)
        result = self.run_check(["repair-claim: lane-a until"])
        self.assertEqual(result.returncode, 1, result.stderr)

    def test_annotated_expired_claim_passes(self):
        for timestamp in ["2000-01-02T03:04Z", "2000-01-02T03:04:05Z",
                          "2000-01-02 03:04 UTC"]:
            for explanation in [" (repairing HOLD)", " investigating a failure"]:
                with self.subTest(timestamp=timestamp, explanation=explanation):
                    result = self.run_check([
                        f"repair-claim: lane-a until {timestamp}{explanation}"])
                    self.assertEqual(result.returncode, 0, result.stderr)
                    self.assertNotIn("could not read", result.stderr)

    def test_annotated_future_claim_refuses_with_actual_expiry(self):
        result = self.run_check([
            "repair-claim: lane-a until 2099-01-02T03:04Z (repairing HOLD)"])
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertIn("until 2099-01-02T03:04:00Z", result.stderr)

    def test_sentence_punctuation_after_timestamp_is_valid(self):
        for punctuation in [".", ",", ";", ":", "!"]:
            with self.subTest(punctuation=punctuation):
                result = self.run_check([
                    f"repair-claim: lane-a until 2099-01-02T03:04Z{punctuation} "
                    "another sentence"])
                self.assertEqual(result.returncode, 1, result.stderr)
                self.assertIn("until 2099-01-02T03:04:00Z", result.stderr)

    def test_timestamp_garbage_remains_unreadable(self):
        result = self.run_check(["repair-claim: lane-a until 2099-01-02T03:04Zgarbage"])
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertNotIn("until 2099-01-02T03:04:00Z", result.stderr)

    MALFORMED = ["2000-XX-02T03:04Z", "2000-01-02T03:04Zgarbage", "2000-01-02T03:04UTCextra",
                 "2000-13-02T03:04Z", "2000-01-02T03:04", "", "14:54Z"]

    def test_malformed_expiry_holds_four_hours_after_its_comment(self):
        # Posted in 2099: the claim still holds, and its expiry is the posting time plus 4 h.
        for timestamp in self.MALFORMED:
            with self.subTest(timestamp=timestamp):
                result = self.run_check([{
                    "body": f"repair-claim: lane-a until {timestamp} (repairing HOLD)",
                    "created": "2099-01-02T03:04:05Z"}])
                self.assertEqual(result.returncode, 1, result.stderr)
                self.assertIn("until 2099-01-02T07:04:05Z", result.stderr)

    def test_malformed_expiry_lapses_four_hours_after_its_comment(self):
        # Posted in 2000: its 4 h ended long ago, so the push goes ahead.
        for timestamp in self.MALFORMED:
            with self.subTest(timestamp=timestamp):
                result = self.run_check([{
                    "body": f"repair-claim: lane-a until {timestamp} (repairing HOLD)",
                    "created": "2000-01-02T03:04:05Z"}])
                self.assertEqual(result.returncode, 0, result.stderr)

    def test_malformed_expiry_without_a_posting_time_stays_live(self):
        for created in (None, "yesterday"):
            with self.subTest(created=created):
                comment = {"body": "repair-claim: lane-a until 14:54Z"}
                if created:
                    comment["created"] = created
                result = self.run_check([comment])
                self.assertEqual(result.returncode, 1, result.stderr)
                self.assertIn("until 9999-12-31T23:59:59Z", result.stderr)

    def test_release_in_other_pr_does_not_clear_claim(self):
        result = self.run_check([], prs=[
            {"number": 41, "comments": ["repair-claim-released:"]},
            {"number": 42, "comments": ["repair-claim: lane-a until 2099-01-02T03:04Z"]}])
        self.assertEqual(result.returncode, 1, result.stderr)

    def run_hook_check(self, branches, held, remote_url="https://github.com/OWNER/REPO.git",
                       held_repo="OWNER/REPO"):
        hook = (ROOT.parent.parent / ".githooks" / "pre-push").read_text(encoding="utf-8")
        function = hook[hook.index("prepush_claim_check_final() {"):]
        function = function[:function.index("\n}\n") + 3]
        checker = self.dir / "checker.py"
        checker.write_text("import sys\nargs = sys.argv\nraise SystemExit(1 if "
                           "args[args.index('--branch') + 1] == " + repr(held) +
                           " and args[args.index('--repo') + 1] == " + repr(held_repo) +
                           " else 0)\n", encoding="utf-8")
        # Execute the actual hook function with isolated git/Python commands;
        # no expensive gates or real GitHub reads are part of this fixture.
        script = self.dir / "hook.sh"
        script.write_text(function + """
git() { echo https://github.com/OWNER/REPO.git; }
run_checker() { python3 "$CHECKER" "$@"; }
PULP_PYTHON=run_checker
PREPUSH_REMOTE_URL=""" + repr(remote_url) + """
prepush_claim_check_final
""", encoding="utf-8")
        records = []
        for branch, sha in branches:
            records.append(f"refs/heads/source {sha} {branch} {'0' * 40}")
        env = {**os.environ, "ROOT": str(ROOT.parent.parent), "CHECKER": str(checker),
               "PREPUSH_UPDATE_RECORDS": "\n".join(records)}
        return subprocess.run(["bash", str(script)], env=env, capture_output=True, text=True, encoding="utf-8")

    def test_hook_checks_second_branch(self):
        result = self.run_hook_check([("refs/heads/free", "a" * 40),
                                      ("refs/heads/held", "a" * 40)], "held")
        self.assertEqual(result.returncode, 1, result.stderr)

    def test_hook_all_free_branches_pass(self):
        result = self.run_hook_check([("refs/heads/free", "a" * 40),
                                      ("refs/heads/also-free", "a" * 40)], "held")
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_hook_uses_push_destination_instead_of_origin(self):
        for url in ["https://github.com/OTHER/DEST.git",
                    "git@github.com:OTHER/DEST.git"]:
            with self.subTest(url=url):
                result = self.run_hook_check([("refs/heads/held", "a" * 40)], "held",
                                             remote_url=url, held_repo="OTHER/DEST")
                self.assertEqual(result.returncode, 1, result.stderr)
                result = self.run_hook_check([("refs/heads/held", "a" * 40)], "held",
                                             remote_url=url, held_repo="OWNER/REPO")
                self.assertEqual(result.returncode, 0, result.stderr)

    def test_hook_skips_deletions_and_tags(self):
        result = self.run_hook_check([("refs/heads/held", "0" * 40),
                                      ("refs/tags/held", "a" * 40),
                                      ("refs/heads/free", "a" * 40)], "held")
        self.assertEqual(result.returncode, 0, result.stderr)
        # A deletion in a SHA-256 repository sends 64 zeros.
        result = self.run_hook_check([("refs/heads/held", "0" * 64),
                                      ("refs/heads/free", "a" * 64)], "held")
        self.assertEqual(result.returncode, 0, result.stderr)

    LANE_CLAIM = "repair-claim: repair-lane/repair until 2099-01-02T03:04Z"

    def test_a_non_repair_pusher_passes_a_repair_lane_claim(self):
        # pulp#13127 and #13146 (2026-11-30): owner pushes were refused by the repair lane's claim.
        for lane in ["repair-lane/repair", "drain-operator/operator", "Repair-Lane/repair-2"]:
            for env in [None, {"SHIPYARD_CLAIM_OWNER": "c4a-row2b"}]:
                with self.subTest(lane=lane, env=env):
                    result = self.run_check([{"id": 5, "body": f"repair-claim: {lane} until 2099-01-02T03:04Z"}],
                                            extra_env=env)
                    self.assertEqual(result.returncode, 0, result.stderr)
                    self.assertIn(f"claim-fence: a pusher that is not a repair lane supersedes repair-lane claim {lane} "
                                  f"on OWNER/REPO#42 until 2099-01-02T03:04:00Z (comment 5)", result.stderr)

    def test_an_unset_owner_passing_a_repair_lane_claim_is_warned_it_may_be_a_lane(self):
        claim = [{"id": 5, "body": self.LANE_CLAIM}]
        warning = ("claim-fence: SHIPYARD_CLAIM_OWNER is unset. If you are a repair lane, "
                   "your owner export is missing: do not push.")
        result = self.run_check(claim)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("a pusher that is not a repair lane supersedes repair-lane claim repair-lane/repair",
                      result.stderr)
        self.assertNotIn("owner push", result.stderr)
        self.assertIn(warning, result.stderr)
        # A named non-repair pusher gets no such warning.
        result = self.run_check(claim, extra_env={"SHIPYARD_CLAIM_OWNER": "c4a-row2b"})
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertNotIn("is unset", result.stderr)

    def test_a_claim_a_repair_lane_took_from_the_owner_gives_way(self):
        result = self.run_check([
            {"id": 5, "body": "repair-claim: team-lead until 2099-01-02T03:04Z"},
            {"id": 6, "body": "repair-claim-taken: repair-lane/repair from team-lead reason=x"}])
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("a pusher that is not a repair lane supersedes repair-lane claim repair-lane/repair on OWNER/REPO#42", result.stderr)
        self.assertIn("(comment 6)", result.stderr)

    def test_a_repair_lane_is_refused_by_another_repair_lanes_claim(self):
        claim = [{"id": 5, "body": self.LANE_CLAIM}]
        for owner in ["repair-lane/repair-2", "drain-operator/operator"]:
            result = self.run_check(claim, extra_env={"SHIPYARD_CLAIM_OWNER": owner})
            self.assertEqual(result.returncode, 1, result.stderr)
            self.assertIn("live repair-claim repair-lane/repair", result.stderr)
            self.assertNotIn("supersedes", result.stderr)
        # A lane that recorded a claim in its worktree but exported no owner is still a lane.
        _, lane = self.worktrees()
        self.record(lane, pr=99, comment_id=9, owner="repair-lane/repair-2")
        result = self.run_check(claim, cwd=lane)
        self.assertEqual(result.returncode, 1, result.stderr)
        # The same claim passes a pusher with no owner and no record.
        self.assertEqual(self.run_check(claim).returncode, 0)
        main = self.dir / "main"
        self.assertEqual(self.run_check(claim, cwd=main).returncode, 0, "record leaked into the main worktree")
        # Its own claim does not refuse it.
        own = {"SHIPYARD_CLAIM_OWNER": "repair-lane/repair"}
        self.assertEqual(self.run_check(claim, extra_env=own).returncode, 0)

    def test_a_non_repair_claim_still_blocks_every_other_pusher(self):
        claim = [{"id": 6, "body": "repair-claim: team-lead until 2099-01-02T03:04Z"}]
        for env in [None, {"SHIPYARD_CLAIM_OWNER": "vellum-lead"}, {"SHIPYARD_CLAIM_OWNER": "repair-lane/repair"}]:
            result = self.run_check(claim, extra_env=env)
            self.assertEqual(result.returncode, 1, result.stderr)
            self.assertIn("live repair-claim team-lead", result.stderr)
        # The same pushers pass when the claim is a repair lane's instead.
        for env in [None, {"SHIPYARD_CLAIM_OWNER": "vellum-lead"}]:
            self.assertEqual(self.run_check([{"id": 5, "body": self.LANE_CLAIM}], extra_env=env).returncode, 0)

    def test_a_repair_lane_claim_beside_another_owners_claim_refuses(self):
        comments = [{"id": 5, "body": self.LANE_CLAIM},
                    {"id": 6, "body": "repair-claim: team-lead until 2099-01-02T03:04Z"}]
        result = self.run_check(comments, extra_env={"SHIPYARD_CLAIM_OWNER": "vellum-lead"})
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertIn("live repair-claim team-lead", result.stderr)
        self.assertNotIn("supersedes", result.stderr)
        # The note is for a push that goes ahead: a second PR's refusal prints none.
        result = self.run_check([], prs=[{"number": 41, "comments": [{"id": 5, "body": self.LANE_CLAIM}]},
                                         {"number": 42, "comments": [{"id": 6, "body": comments[1]["body"]}]}])
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertNotIn("supersedes", result.stderr)

    def test_live_foreign_claim_refuses(self):
        result = self.run_check(["repair-claim: lane-a until 2099-01-02T03:04Z"])
        self.assertEqual(result.returncode, 1)
        self.assertIn("live repair-claim lane-a", result.stderr)

    def test_refusal_names_the_own_claim_fix_with_the_claim_id(self):
        result = self.run_check(["repair-claim: lane-a until 2099-01-02T03:04Z"])
        self.assertEqual(result.returncode, 1)
        self.assertIn("If this is your own claim, set PULP_REPAIR_CLAIM_ID=<claim-id> in the environment of the retry command and push again.", result.stderr)
        # The advertised fix works: the same claim id passes once named.
        self.assertEqual(self.run_check(["repair-claim: lane-a until 2099-01-02T03:04Z"],
                                        extra_env={"PULP_REPAIR_CLAIM_ID": "lane-a"}).returncode, 0)

    def test_own_claim_passes(self):
        self.assertEqual(self.run_check(["repair-claim: lane-a until 2099-01-02T03:04Z"], own="lane-a").returncode, 0)

    def test_expired_claim_passes(self):
        self.assertEqual(self.run_check(["repair-claim: lane-a until 2000-01-02T03:04Z"]).returncode, 0)
        self.assertEqual(self.run_check(["repair-claim: lane-a until 2000-01-02 03:04 UTC"]).returncode, 0)
        self.assertEqual(self.run_check(["repair-claim: lane-a until 2000-01-02T03:04 UTC"]).returncode, 0)

    def test_id_release_passes(self):
        self.assertEqual(self.run_check(["repair-claim: OWNER/REPO until 2099-01-02T03:04Z", "repair-claim-released: OWNER/REPO"]).returncode, 0)

    def test_bare_release_passes(self):
        self.assertEqual(self.run_check(["repair-claim: lane-a until 2099-01-02T03:04Z", "repair-claim-released:"]).returncode, 0)

    def test_read_failure_passes_with_warning(self):
        bad = self.dir / "bad"
        bad.write_text("#!/bin/sh\necho unavailable >&2\nexit 7\n", encoding="utf-8")
        bad.chmod(0o755)
        env = os.environ.copy()
        env["PULP_CLAIM_CHECK_GH"] = str(bad)
        result = subprocess.run(["python3", str(TOOL), "--repo", "OWNER/REPO", "--branch", "feature/test"], env=env, text=True, encoding="utf-8", capture_output=True)
        self.assertEqual(result.returncode, 0)
        self.assertIn("claim check could not read", result.stderr)

    def test_malformed_response_warns_instead_of_crashing(self):
        def response(nodes):
            return {"data": {"repository": {"pullRequests": {
                "nodes": [{"number": 42, "comments": {
                    "nodes": nodes, "pageInfo": {"hasNextPage": False}}}],
                "pageInfo": {"hasNextPage": False}}}}}
        for payload in [None, [], response([None]), response([{"body": None}]),
                        response([{"body": 42}]), response([{}])]:
            with self.subTest(payload=payload):
                bad = self.dir / "malformed.py"
                bad.write_text("print(" + repr(json.dumps(payload)) + ")\n", encoding="utf-8")
                env = {k: v for k, v in os.environ.items()
                       if k not in ("PULP_SKIP_CLAIM_CHECK", "PULP_REPAIR_CLAIM_ID")}
                env["PULP_CLAIM_CHECK_GH"] = shlex.join([sys.executable, str(bad)])
                result = subprocess.run([sys.executable, str(TOOL), "--repo", "OWNER/REPO",
                                         "--branch", "feature/test"], env=env, text=True,
                                        encoding="utf-8", capture_output=True)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertIn("claim check could not read", result.stderr)
                self.assertNotIn("Traceback", result.stderr)

    def test_unreadable_claim_time_counts_as_live(self):
        result = self.run_check(["repair-claim: lane-a until 2026-13-45T03:04Z"])
        self.assertEqual(result.returncode, 1)

    def run_owner_guard(self, requested_owner=None):
        # Exercise Git's actual hook entrypoint and ref update in an isolated
        # local repository. Unrelated expensive gates are absent in the fixture.
        repo = self.dir / "owner-repo"
        remote = self.dir / "destination.git"
        (repo / "tools" / "scripts").mkdir(parents=True)
        (repo / ".githooks").mkdir()
        source = ROOT / "worktree_lineage.sh"
        target = repo / "tools/scripts/worktree_lineage.sh"
        target.write_bytes(source.read_bytes())
        target.chmod(0o755)
        hook = repo / ".githooks/pre-push"
        hook.write_bytes((ROOT.parent.parent / ".githooks/pre-push").read_bytes())
        hook.chmod(0o755)
        (repo / "tools/scripts/gate_host_policy.sh").write_text(
            "pulp_gate_host_builds_reserved() { return 1; }\n", encoding="utf-8")
        env = {k: v for k, v in os.environ.items()
               if not k.startswith(("GIT_", "PULP_"))}
        env["GIT_CONFIG_NOSYSTEM"] = "1"
        env["GIT_CONFIG_GLOBAL"] = os.devnull
        def git(*args):
            return subprocess.run(["git", *args], cwd=repo, env=env,
                                  check=True, capture_output=True, text=True, encoding="utf-8")
        git("init", "-q")
        git("init", "-q", "--bare", str(remote))
        git("config", "user.email", "test@example.invalid")
        git("config", "user.name", "test")
        git("config", "core.hooksPath", ".githooks")
        (repo / "marker").write_text("fixture\n", encoding="utf-8")
        git("add", "marker")
        git("commit", "-qm", "fixture")
        subprocess.run(["bash", str(target), "mark", "--status", "active", "--owner", "recorded-owner"],
                       cwd=repo, env=env, check=True, stdout=subprocess.DEVNULL)
        # This bypass exists only inside the disposable hook fixture. The real
        # repair push must execute every required gate.
        env["PULP_SKIP_PREPUSH"] = "1"
        env["PYTHON"] = sys.executable
        if requested_owner is not None:
            env["PULP_AGENT_OWNER"] = requested_owner
        result = subprocess.run(["git", "push", str(remote), "HEAD:refs/heads/test"],
                                cwd=repo, env=env, capture_output=True, text=True, encoding="utf-8")
        remote_head = git("ls-remote", str(remote), "refs/heads/test").stdout.strip()
        return result, remote_head

    def test_hook_owner_guard_refuses_foreign_owner(self):
        result, remote_head = self.run_owner_guard("foreign-owner")
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertIn("ownership does not match", result.stderr)
        self.assertEqual(remote_head, "")

    def test_hook_owner_guard_allows_matching_owner(self):
        result, remote_head = self.run_owner_guard("recorded-owner")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue(remote_head, result.stderr)

    def test_hook_owner_guard_allows_unset_owner(self):
        result, remote_head = self.run_owner_guard()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue(remote_head, result.stderr)

    def test_hook_checks_claims_on_every_allowed_push_path(self):
        hook = (ROOT.parent.parent / ".githooks" / "pre-push").read_text(encoding="utf-8")
        skip = hook.index('prepush_receipt_note skipped all-gates "PULP_SKIP_PREPUSH=1"')
        self.assertIn("prepush_claim_check_final", hook[skip:hook.index("exit 0", skip)])
        clean = hook.index("    _prepush_final_verdict_line\n    exit 0")
        self.assertIn("prepush_claim_check_final", hook[hook.rindex("if [ \"$fail\" = \"0\" ]", 0, clean):clean])
        demoted = hook.index("gate failures present but demoted by env override")
        self.assertIn("prepush_claim_check_final", hook[demoted:hook.index("exit 0", demoted)])

    def test_no_pr_passes(self):
        self.assertEqual(self.run_check([], pr=False).returncode, 0)


if __name__ == "__main__":
    unittest.main()
