# Contributing to InferDeck

Thank you for your interest in InferDeck! This guide covers the basics of getting started.
[AGENTS.md](AGENTS.md) has the full engineering guide.

## Development Setup

Prerequisites are listed in the [README](README.md#prerequisites).

```powershell
git submodule update --init --recursive
pnpm install

# Gateway and provider DLLs
cmake -S . -B build -G "Visual Studio 17 2022" -A x64 `
  -DCMAKE_TOOLCHAIN_FILE="$env:VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake" `
  -DINFERDECK_BUILD_TESTS=ON
cmake --build build --config Release --parallel

# Dashboard dev server, proxying to a running gateway
pnpm dev:dashboard
```

## Tests

```powershell
ctest --test-dir build -C Release --output-on-failure -L "unit|integration"
pnpm --filter dashboard typecheck
pnpm --filter dashboard test
node --test 'Testing/*.test.mjs'
npm ci --prefix mcp
npm test --prefix mcp
```

## Project Structure

- `apps/inferdeck-gateway/` - Gateway executable
- `apps/dashboard/` - React dashboard (Vite + Tailwind); build output in `apps/inferdeck-gateway/static/` is committed
- `libs/` - Gateway routes, model coordinator, provider ABI and runtimes, observability, foundation
- `mcp/` - Optional MCP server (Node)
- `config/` - Configuration files
- `tests/` - C++ integration and parity suites
- `Testing/` - Contract tests and manual harnesses

## Branch Naming

- `feature/description` - New features
- `fix/description` - Bug fixes
- `docs/description` - Documentation changes

## Commit Messages

Use conventional commits:

```
feat: add GPU thermal throttling support
fix: resolve queue deadlock on mode switch
docs: update architecture diagram
```

## Before Submitting

1. Run the tests above; all must pass
2. If the dashboard changed, run `pnpm --filter dashboard build` and commit `apps/inferdeck-gateway/static/`
3. Link any related issues in the PR body

## Reporting Issues

Use the provided issue template when creating a new issue. Include:

- Steps to reproduce
- Expected behavior
- Actual behavior
- Environment (OS, GPU, InferDeck version)
