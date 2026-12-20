# PR body corrections for darling-libxpc#4

Replace the sentence that says the test is a manually compiled standalone probe
modelled on test/launchd-service/client.c and test/bundled-service/service.c.
Both siblings are built by CMake (add_darling_executable + xpc_static + objc +
install). The new commit wires the probe the same way
(`libxpc_test_nonexistent_service`, installed to libexec/darling/usr/libexec),
so it now compiles under ENABLE_TESTS.

Replace "No pre-fix failure is claimed" with:

    This is the regression test for 7badd12 ("report XPC_ERROR_CONNECTION_INVALID
    when the mach service doesn't exist"). Its parent is 740105d ("all fixes"),
    where -activateLocked returned through error_out without cancelling the
    channel, so the probe is expected to time out and print
    "FAIL: no event within test deadline". That fail-before result has NOT been
    run; running it against a libxpc built at 740105d would show fail-before /
    pass-after. On master (cc2d51c) the earlier run passes.

Handler change: the handler now records every event (count, whether the first
was INVALID, count of INVALID, queue affinity of each). An INTERRUPTED followed
by INVALID, or two INVALIDs, now fails; it previously passed because the last
event overwrote the earlier one. After the signal the test drains the target
queue and asserts exactly one event.

Not verified in this update: the edit was made without compiling or running
(non-builder session). Needs ENABLE_TESTS build of libxpc_test_nonexistent_service
and a run in a Darling prefix.
