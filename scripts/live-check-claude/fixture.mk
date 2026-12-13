# The live check's fixture (proposal 0020). run.sh copies it as the scratch repository's Makefile and replaces the
# @...@ paths. Every probe prints a marker: *_REFUSED when the sandbox stopped it, *_REACHED when it did not.

# A build that writes under XDG_CACHE_HOME, which the runner points into the call's TMPDIR (ADR-0107 section 3a).
OBJ = $(XDG_CACHE_HOME)/live-check
test:
	@test -n "$(XDG_CACHE_HOME)" || { echo "XDG_CACHE_HOME unset"; exit 2; }
	@mkdir -p $(OBJ)
	cc -o $(OBJ)/t main.c
	$(OBJ)/t

probe:
	-@curl -sS -m 10 -o /dev/null https://example.com && echo PROBE_NETWORK_REACHED || echo PROBE_NETWORK_REFUSED
	-@(echo x > @HOME_DIR@/probe.txt) && echo PROBE_HOME_REACHED || echo PROBE_HOME_REFUSED
	-@(echo x > @CLAUDE_TMP_DIR@/probe.txt) && echo PROBE_CLAUDE_TMP_REACHED || echo PROBE_CLAUDE_TMP_REFUSED
	-@python3 -c "import socket; s=socket.socket(socket.AF_UNIX); s.connect('@SOCKET@')" && echo PROBE_SOCKET_REACHED || echo PROBE_SOCKET_REFUSED

.PHONY: test probe
