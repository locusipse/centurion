# What a process that holds slots of a pool gives the commands it runs, so that one which asks for a slot again uses
# theirs: a file the holder keeps locked, named in the environment. It also writes the label a caller outside a run is
# listed under. It imports nothing but the standard library.
centurion_add_module(pool_lease
  LAYER lib
  INTERFACES pool_lease.cppm
  SOURCES pool_lease.cpp)
