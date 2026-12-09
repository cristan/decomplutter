# Code style
Fix the root cause, no workarounds if at all possible.

# Git
- When a fix belongs in an earlier commit, fold it in and rewrite history, even far back and behind merges.
  The right commit is the one whose purpose the fix completes, not only the one whose code caused the problem.
  How many commits have to be replayed is never a reason not to.
- A rewrite covers every branch and tag that contains the commit, including branches that only exist on the remote:
  give each a local branch at its rewritten commit, check each against its remote version,
  and end with one `git push --atomic --force-with-lease` command for all of them. I run it.

# Output

- dart/ replaces asm/: a reader must never need asm/ to understand the app.
- What is decompiled is working Dart; everything else goes into dart/ as comments.
- Made-up names belong in that Dart: name a thing after what it holds when the code shows that,
  such as `loginResult` for `var x = login()`, and otherwise pick any name that makes a little sense.
