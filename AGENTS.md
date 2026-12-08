# Output

- dart/ replaces asm/: a reader must never need asm/ to understand the app.
- What is decompiled is working Dart; everything else goes into dart/ as comments.
- Made-up names belong in that Dart: name a thing after what it holds when the code shows that,
  such as `loginResult` for `var x = login()`, and otherwise pick any name that makes a little sense.
