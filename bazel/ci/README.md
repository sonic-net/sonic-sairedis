# Bazel CI checks

These checks support the VS, Python 3, VPP-disabled build with swss-common's
default YANG configuration. The workflow is configured to run them in native
Trixie AMD64 and ARM64 containers. The Make workflows retain the wider
configuration matrix.

## Dependency resolution evidence

The root `MODULE.bazel.lock` is generated and ignored, not committed. A clean
checkout must build the required targets and run the tests without an existing
lockfile. Use `--lockfile_mode=update` in CI and local commands so Bazel can
generate resolution state. Use the maintained registry `main` URL in `.bazelrc`.
Keep module versions, source revisions, integrity hashes, and shared toolchain
and package snapshots pinned in their checked-in declarations.

Each native architecture job is configured to retain these files under
`artifacts/validation/dependencies/`:

- `MODULE.bazel.lock`: the generated Bazel resolution state.
- `dependency-graph.json`: the configured dependency graph for the built targets and tests.
- `manifest.json`: the checked-out revision, architecture, configuration, and
  evidence hashes.

The validation artifact retains this generated evidence separately from the
checked-in input declarations. Use the evidence for the relevant run to audit
its selected dependencies; a saved lockfile alone does not guarantee that
mutable inputs will resolve identically later. Confirm that the root
`MODULE.bazel.lock` is ignored and untracked, and that generation leaves tracked
files unchanged when validating changes to this workflow.

CI records the observed registry `main` revision in `registry-inputs.json`.
`prepare_registry.py` keeps the tracked `main` and BCR endpoints in a controlled
alternate rc file, adds only the existing cache and downloader settings, and
launches Bazel with that file. It retains both `declared.bazelrc` and
`effective.bazelrc`; the observed commit is evidence and is not substituted for
the maintained endpoint. The package verifier hashes and rechecks the selected
configuration and requires each fetched module version and registry source hash
to match the declarations and selected registry. Stale lock entries from other
registries cannot satisfy that check.

Each native job also retains `sai-generator-actions.json` for the three
`GenerateSaiStub` actions and `sai-generator-exec-dependencies.json` for the
execution-configured `//bazel/sai:generate_stub` dependency graph. Together they
show the action executable and the selected Python runtime inputs.

## Verified GitHub build inputs

Before local Bazel commands, run `bash bazel/ci_downloader.sh`. Native CI and
native CodeQL run the same preparation. It verifies the landed shared GitHub
reader, public downloader configuration, and Cosmos 4.0.2 manifest before
exposing the five verified inputs through Bazel's `--distdir` setting. The
generated `artifacts/validation/sairedis-github-inputs.bazelrc` is imported by
the tracked `.bazelrc`; failed preparation leaves any prior configuration
unchanged. The validation artifact retains the input receipt and bootstrap
hashes. Explicit downloader settings retained by `prepare_registry.py` follow
these public defaults and keep their precedence.

## Required targets

`required-targets.json` lists the canonical aggregate, eleven tests that do not
require external services, and all 16 public package labels. The three
development debug labels alias runtime debug labels, producing 13 unique tar
outputs.

Keep required labels explicit. When a target changes, update the manifest and
workflow together, and preserve the existing test membership and execution
policy.

## Source ownership and reachability

`check_source_reachability.py` reads aquery JSON from standard input and writes
a concise JSON report before returning a failure. Run it from the repository
root:

```sh
bazel aquery --jobs=4 --lockfile_mode=update \
  --output=jsonproto --noinclude_artifacts --include_commandline \
  'mnemonic("CppCompile", deps(//:canonical_outputs))' \
  | python3 bazel/ci/check_source_reachability.py \
      --manifest bazel/ci/expected_no_vpp_sources.json \
      --output artifacts/validation/source-reachability.json
```

Use `set -o pipefail` when running that pipeline in an interactive shell so a
Bazel failure is preserved. Add `--config=aarch64` to the Bazel command in a
native Trixie ARM64 environment.

The source manifest contains 365 distinct source paths and 373 reviewed
target/source pairs. Each pair must occur once. This prevents a test compile
from hiding a missing production compile of the same source. Generated
metadata, SAI entry stubs, and the Python wrapper must come from their declared
Bazel output paths; SAI support sources must come from the pinned archive.
External dependency and execution-tool compilations receive no component
coverage credit.

The checker reports configuration identities for diagnosis. It does not prove
platform equivalence, compiler execution, or CodeQL extraction. The selected
source set was measured from the AMD64 Make reference; ARM64 still requires
native execution evidence.

Upstream Sairedis at `c41b95c`, with SAI v1.19.2, compiled 374 component
translation units in a native Trixie AMD64 Make build. The 35 configure
probes are excluded. The seven new sources include the non-ASAN Syncd test
of `Asan.cpp`; `AsanCtor.cpp` is only linked in ASAN daemon builds. See the
[Make compiler trace and Bazel source owners](https://gist.github.com/securely1g/a0401a3ae7f432bc3ff66db1eaa151c0/b2e1baf91f1b703283627706a271a52bfbda2439).

Through upstream `d2377db5`, the Makefile updates add VPP debug-counter sources,
the sFlow unit test and linker wrappers under `if USE_VPP`. With VPP disabled,
the Make source lists still match the 373 target/source pairs audited at
`c41b95c` with the same SAI gitlink. The BVI admin state change adds one more
VPP test linker wrapper, `sw_interface_feature_enable_disable`, under the same
`if USE_VPP`. The in-place route update adds two more, `vpp_route_stats_query`
and `vpp_route_stats_dump_all`. Subnet decap adds two more,
`vpp_sonic_ext_subnet_decap_supported` and `vpp_sonic_ext_subnet_decap_add_del`.
The Barefoot init path removal drops the unused `SONIC_ASIC_PLATFORM_BAREFOOT`
conditional from `configure.ac`.

The manifest guards the exact tracked `Makefile.am` path set, `configure.ac`,
and the `SAI` gitlink. It checks both Git index bytes and working-tree bytes.
There is no automatic refresh mode. When Make source inputs change:

1. Build and audit the matching Make profile to obtain its source inventory.
2. Review the Bazel owner of every source, including any deliberate library
   factoring used by an executable or test.
3. Update the source union, target/source pairs, generated-source mappings,
   reviewed pair identity, and Make input hashes together.

A new Bazel query supplies observed results; it does not supply the expected
source contract by itself.

## VPP analysis-only contract

The separate VPP CI check uses empty SDK and runtime-metadata providers only
for configured analysis. Its compile-action query is rooted at the packaged
outputs, including Syncd debug symbols, rather than standalone archives:

```sh
bazel aquery --jobs=4 --lockfile_mode=update \
  --//:enable_vpp=true \
  --//:vpp_sdk=//bazel:vpp_sdk_analysis_stub \
  --//:vpp_runtime_metadata=//bazel:vpp_runtime_metadata_analysis_stub \
  --output=jsonproto --noinclude_artifacts --include_commandline \
  'mnemonic("CppCompile", deps(set(//:runtime_packages.json //syncd:syncd_pkg.debug_symbols)))' \
  > /tmp/sairedis-vpp-actions.json
python3 bazel/ci/check_vpp_analysis.py \
  --actions /tmp/sairedis-vpp-actions.json --makefile vslib/Makefile.am
```

Run the verifier only if the query succeeds. It requires the exact VPP source
set in Make's `USE_VPP` block, allowing assignment whitespace changes, and
`-DUSE_VPP` on every VPP C++ compile and both non-VPP-directory dispatch sources.
The C translation units retain Make's distinct macro policy. The CI-only stubs
are visible to the root package, where the provider-forwarding label flags live.
VPP runtime metadata is selected only for the VS backend, like DASH metadata.

The offline `test_check_vpp_analysis.py` controls cover whitespace, missing or
extra reachable sources, missing dispatch actions/macros, duplicate bad compile
actions and the package-rooted workflow query. They do not execute Bazel.
Neither these fixtures nor successful stub analysis establish real SDK
compilation, linking, package payload correctness, debug-symbol pairing or VPP
runtime behavior. Those remain separate real-SDK validation gates.

## Package and debug verification

`verify_packages.py` consumes already built package outputs. It resolves one
tar per public label in the selected Bazel configuration and requires the
three alias mappings and 13 unique outputs in `required-targets.json`.
`package-contract.json` describes the component layout and ELF expectations.

The verifier checks:

- Exact non-directory paths, types, symlink targets, and metadata explicitly
  declared by the component package rules.
- ELF class, native machine, little-endian encoding, type, and SONAME for each
  packaged binary.
- Matching runtime/debug build IDs, nonempty file-backed debug sections, and
  debuglink filenames and CRCs for all 14 pairs.
- A GDB `info line sai_api_initialize` lookup using the paired libsairedis
  symbols, without executing the target.
- Label/output mapping, hashes, checked configuration, and dependency pins in
  the artifact provenance report. Resolve SAI, Common, and build-infra's actual
  canonical repositories, check their fetched module versions against the root
  declarations, and retain the selected registry source hashes.
- Agreement between the SAI module's source provenance and the Make gitlink.

Inherited tar defaults and differences from the Make package inventory are
reported as observations. They are not silently rewritten as new component
requirements. The verifier reports scoped check success separately from Make
metadata parity and deployed runtime closure.

When package declarations intentionally change, review the contract against
the source declarations and the matching Make inventory. Preserve the
distinction between explicitly declared metadata and inherited defaults.
Do not populate expected values automatically from a newly produced archive.

Use a fresh artifact directory for each run. The verifier writes its validation
report before returning a failure. On success it copies the 13 unique tar
outputs, their provenance, and the generated dependency evidence into that
directory. Use
`python3 bazel/ci/verify_packages.py --help` for the current command interface.
