Build profiles: make OMIT=... leaves subsystems out

make OMIT="gql native_graph period spatial fts vector kv" builds without
any of them; an unknown name stops the build. Each left-out file
compiles into stubs: calls that need it fail with SQLSTATE 0A000 naming
the OMIT item, index maintenance becomes a no-op so queries scan and
return the same rows, and MATCH ANY and valid-time filters fall back to
their general plans.

make test-profile builds the smallest profile into build/profile-min and
runs tests/build_profile.sh, which also fails on a full build.
docs/build-profiles.md describes the names, the behavior and the size.
