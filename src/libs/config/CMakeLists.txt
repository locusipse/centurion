# Centurion's home directory and its `config.toml` (ADR-0114): the home's location and a small reader for the subset of TOML
# the installer writes. A library with no policy: what a setting means is the caller's.
centurion_add_module(config
  LAYER lib
  INTERFACES config.cppm
  SOURCES config.cpp)
