# What the system says of a process beyond its id: the unique id it was given, and the process it holds responsible for it.
# Shared by the host, which names a call's processes by them, and the anchor program that makes them true. Imports nothing
# but the standard library, so a program that uses it links nothing else.
centurion_add_module(process_identity
  LAYER lib
  INTERFACES process_identity.cppm
  SOURCES process_identity.cpp)
