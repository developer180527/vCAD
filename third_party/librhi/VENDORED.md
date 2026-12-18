# librhi, vendored

A copy of [librhi](https://github.com/developer180527/librhi) (MIT OR Apache-2.0, LICENSE-MIT and
LICENSE-APACHE here), at commit **70b1c09e3d7431a481c4a84a8ac07a7af5faa840**, taken with `git
archive`: only what building the library and its presentation module needs. No tests, examples or
docs. Kept here because librhi is private, so no build and no CI job needs a token to read it.

Do not edit it here; change librhi and re-vendor. To move to another commit, from librhi's checkout:

```bash
git archive <commit> CMakeLists.txt LICENSE-MIT LICENSE-APACHE README.md cmake include src shaders extras tools | tar -x -C <vCAD>/third_party/librhi
```

after emptying the folder (keep this file), then update the commit above and `LIBRHI_PIN` in
`cmake/CadLibrhi.cmake`, build, and run the renderer tests. To build against a live checkout instead,
configure with `-DCAD_LIBRHI_DIR=/path/to/librhi`.
