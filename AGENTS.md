# Code style
Fix the root cause, no workarounds if at all possible. Exception: a workaround that takes little code and solves nearly as many cases in real apps as the real fix would. Count those cases first.
- Don't write code for just one method or class when others need it too. For example, compiled apps have lost many return types: work them out from what each method returns, instead of only filling in `String` for `toString`.
- Don't let decomplutter search the Dart it just wrote, for example with a regex to find a function's closures. It knew where they were while writing them, so let it remember that.

# Git
- When a fix belongs in an earlier commit, fold it in and rewrite history, even far back and behind merges.
  The right commit is the one whose purpose the fix completes, not only the one whose code caused the problem.
  How many commits have to be replayed is never a reason not to.
- A rewrite covers every branch and tag that contains the commit, including branches that only exist on the remote:
  give each a local branch at its rewritten commit, check each against its remote version,
  and end with one `git push --atomic --force-with-lease` command for all of them. I run it.

# Output

- Ideally, what is decompiled is working Dart. What we cannot decompile yet goes into dart/ as comments. However, the compiled app sometimes lacks what Dart needs to compile, such as types, parameters or access to a private name. Non-compiling Dart that correctly describes the code is better than no Dart at all.
- Someone reading dart/ should be able to work out everything the app does.
  That's why a function's address is written above it, so a call in the assembly (`bl #0xdcf3b0`) leads to the function it calls,
  and why a function keeps its assembly unless its Dart says everything that assembly does.
- Made-up names belong in that Dart: name a thing after what it holds when the code shows that,
  such as `loginResult` for `var x = login()`, and otherwise pick any name that makes a little sense.

# Apps without source
- Never name such an app in commit messages, comments or testapp/, nor quote its names or strings.

# Test app
- Before improving how an app is decompiled, find the testapp/ feature that compiles to the same assembly,
  and compare its decompiled Dart with its source. Add a minimal feature only when none does.
- The test app serves real apps: change it to reproduce what real apps do, not to raise how much of it decompiles.
