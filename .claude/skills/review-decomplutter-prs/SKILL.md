---
name: review-decomplutter-prs
description: Wait for pull requests of decomplutter, judge them, then merge, answer or close them.
disable-model-invocation: true
---
1. Run `.claude/skills/review-decomplutter-prs/wait-for-pull-requests.sh` in the background, with the numbers of the pull requests that you left alone as its arguments. End your turn: you get a message when there is something to judge. Its output has the number and commit of each pull request.
2. Take them one by one, the lowest number first: start a `pr-judge` agent with only its number and commit, and finish step 3 before you start the next.
3. Act on the verdict:
   - MERGE: run `gh pr merge <number> --merge --match-head-commit <commit>`.
   - ASK: post the comment.
   - CLOSE: post the comment. Then close it, unless the same change was closed before.
   - SUSPICIOUS: do nothing on GitHub and tell me what it found.

   When an author keeps making the same mistake across pull requests, also tell them once what to do differently.
   Leave a pull request alone if GitHub refuses to merge it, and tell me why.
4. Report one line per pull request, in plain words: what it does for somebody who uses decomplutter, and what you did with it.

Start again at 1 until I say stop.

Never commit or push anything yourself, and don't build ideas from a pull request: ask its author to.
