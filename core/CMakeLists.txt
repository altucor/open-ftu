# Platform-independent protocol and mixer logic: no OS headers, builds everywhere (MSVC included).
add_library(ftu_core STATIC src/mixer.c)
target_include_directories(ftu_core PUBLIC include)
ftu_target_defaults(ftu_core)
