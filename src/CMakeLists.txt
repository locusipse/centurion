# First-party targets. Libraries come before the domains and commands that use
# them. Module names are centurion.<domain>[.<name>].

add_subdirectory(host)

add_subdirectory(cmds/centurion)
