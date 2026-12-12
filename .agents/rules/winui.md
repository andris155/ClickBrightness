---
trigger: glob
globs: "*.cpp, *.h, *.idl, *.xaml"
description: "C++/WinRT and WinUI 3 guardrails"
---
- Never edit `Generated Files/`; rebuild to update `.g.h` / `.xaml.g.h`.
- Across `co_await`, capture `get_strong()` / `get_weak()` (never raw `this`) and resume on `winrt::apartment_context` before touching UI.
