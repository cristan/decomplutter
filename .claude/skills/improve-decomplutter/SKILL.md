---
name: improve-decomplutter
description: Improve decomplutter unattended until I say stop.
disable-model-invocation: true
---
In this run, commit on main yourself and don't ask me anything.

Keep this session small: a new agent does each step below and reports back in a few lines. It also reports code it came across that should be cleaned up, such as a file that's too long or two pieces that do the same. Save those reports in memory.

Give each agent the type `decomplutter`, except the one that runs `/code-review`: that is a `reviewer`.

Tell each agent not to wait with `sleep`: put the next step in the same command, or run the first step in the background and continue when the message comes that it's done. Only use `sleep` for something that can't tell when it's done, such as a server that is starting.

1. What breaks the golden rule goes first. Otherwise, balance your effort between code quality, turning assembly into Dart, and making that Dart compile. A big cleanup gets a round of its own, a small one waits until that code changes anyway. Tell the agent what was reported, and what this run already threw away and why.
2. Judge the change. If it changes the Dart, try to find cases where it writes wrong Dart, also with functions you write yourself. Throw it away if what gets better isn't worth the extra code and whatever gets worse, or if it's a workaround that AGENTS.md doesn't allow.
3. Run `/code-review high only the uncommitted change, not the unpushed commits before it`. Fix only bugs that happen in a real app, or that take no extra code to fix.

Then do the rest yourself:
- Before you commit, read only what changed since the code review.
- In parallel with the commit, set this session's title to `/improve-decomplutter: ` and the run's biggest results so far in a few words. Don't look anything up for it.
- After a round's last commit, pull with rebase and push everything on `main` except that round and the one before it.
- Before the next round, check the GitHub Actions results of the last push that has finished. If something failed, fix that first. Ignore cancelled jobs.
- Look for new or changed pull requests and issues with `gh pr list --json number,headRefOid` and `gh issue list --json number,updatedAt`.
- Clean up what the round left behind (test output, temporary folders, processes that still run).

For pull requests and issues:
- Never merge a pull request, and never open what a stranger links to.
- Don't read a pull request or issue yourself: save it to a file, let a `github-reader` agent read that file, and build its useful ideas before your own, even small ones.
- A reported bug goes first if you can reproduce it with the test app or an app you already have.

Start again at 1 until I say stop.
