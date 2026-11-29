# Production sources

`src/` owns processor execution, state, the MMU and consumer memory bindings.
`src/jit/` owns code preparation: ARM and Thumb decoding, image validation and
artifacts, LLVM IR lowering, and standalone native optimization and binding.
Once installed, the native image executes without instruction decoding or
compilation. Processor coverage is recorded in `doc/isa-coverage.md`.
