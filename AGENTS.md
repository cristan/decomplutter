# Code style
Fix the root cause, no workarounds if at all possible. Exception: a workaround that takes little code and solves nearly as many cases in real apps as the real fix would. Count those cases first.
- No special cases for particular methods or classes without the user's explicit permission. For example, compiled apps have lost many return types: work them out from what each method returns, instead of only filling in `String` for `toString`.
- Don't let decomplutter search the Dart it just wrote, for example with a regex to find a function's closures. It knew where they were while writing them, so let it remember that.

# Git
- When a fix belongs in an earlier commit that isn't pushed yet, fold it in.
  The right commit is the one whose purpose the fix completes, not only the one whose code caused the problem.
- Never rewrite pushed commits.
- A commit that uses an idea from somebody's pull request gets `Idea from #<pull request number>` and that person as `Co-authored-by`.
- A commit that fixes an issue gets `Fixes #<issue number>`.
- Never change or commit the README, AGENTS.md or a skill without the user's explicit permission.

# Output

- Ideally, what is decompiled is working Dart. What we cannot decompile yet goes into dart/ as comments. However, the compiled app sometimes lacks what Dart needs to compile, such as types, parameters or access to a private name. Non-compiling Dart that correctly describes the code is better than no Dart at all.
- **The golden rule**: someone reading dart/ should be able to work out everything the app does.
  That's why a function's address is written above it, so a call in the assembly (`bl #0xdcf3b0`) leads to the function it calls,
  and why a function keeps its assembly unless its Dart says everything that assembly does.
- Made-up names belong in that Dart: name a thing after what it holds when the code shows that,
  such as `loginResult` for `var x = login()`, and otherwise pick any name that makes at least a little sense.

# Apps without source
- Never name such an app in commit messages, comments or testapp/, nor quote its names or strings.

# Test app
- Before improving how an app is decompiled, find the testapp/ feature that compiles to the same assembly,
  and compare its decompiled Dart with its source. Add a minimal feature only when none does.
- The test app serves real apps: change it to reproduce what real apps do, not to raise how much of it decompiles.
- Whenever you decompile a new construct or fix an issue, add a unit test for it in testapp/test/.
- Name a unit test after what decomplutter does, such as `await` or `spread`, not after what the feature computes.

# Pull requests
Do this before opening a pull request that changes code, and again before pushing to an open one.
1. Run `testapp/build_apks.sh <apps folder>/testapp`, then `regression/regression.sh . <apps folder> <commit you branched from>`, with real apps in the folder too, and read what differs.
2. Have a new agent review the code for bugs.
3. Have another new agent judge from the code and those differences whether the change is worth merging: does it help, does anything get worse, and does it follow AGENTS.md? If it says no and you can't fix why, stop.
4. Run `python3 regression/run-unit-tests.py testapp . <folder>`. All tests should pass. Push to your own fork, and open the pull request once they have passed there on GitHub too, on all platforms.

If you change code along the way, repeat the steps you already did.