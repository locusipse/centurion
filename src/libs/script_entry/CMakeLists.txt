# The form of a grant's entry for a script: a label and a path inside the folder a command runs in. The grant that is
# checked and the list of approvals read it the same way. It imports nothing but the standard library.
centurion_add_module(script_entry
  LAYER lib
  INTERFACES script_entry.cppm
  SOURCES script_entry.cpp)
