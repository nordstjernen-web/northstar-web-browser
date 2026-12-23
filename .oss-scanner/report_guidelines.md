# How we would like reports written

- One root cause per report. If the same mistake occurs in several places,
  list them all in one report.
- Start the title with the source file, for example "src/layout.c:
  use-after-free when a scroll handler removes the element".
- Keep it under one page, in this order: summary, reproduction, cause,
  suggested fix.
- Give the commit that was tested, the build used (`builddir` or
  `builddir-asan`) and the full command line.
- Attach the reproducer as one self-contained HTML file where possible. If
  it needs a server, include a short Python script.
- Say which thread is affected (engine, GTK, media or audio) and
  whether the bug also shows with the Linux sandbox on.
- Include the sanitizer report or the backtrace with symbols.
