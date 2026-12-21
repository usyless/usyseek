@echo off
setlocal
pushd "%~dp0"

where cargo >nul 2>nul
if errorlevel 1 (
    echo [update-dependencies] cargo not found in PATH.
    goto :fail
)

cargo upgrade --version >nul 2>nul
if errorlevel 1 (
    echo [update-dependencies] cargo-edit not found. Installing cargo-edit...
    cargo install --locked cargo-edit
    if errorlevel 1 goto :fail
)

echo [update-dependencies] Upgrading rust/Cargo.toml ^(including incompatible^)...
cargo upgrade --manifest-path rust/Cargo.toml --incompatible
if errorlevel 1 goto :fail

echo [update-dependencies] Updating rust/Cargo.lock...
cargo update --manifest-path rust/Cargo.toml
if errorlevel 1 goto :fail

echo [update-dependencies] Checking Rust build...
cargo check --manifest-path rust/Cargo.toml
if errorlevel 1 goto :fail

for /d %%D in (build build-*) do (
    if exist "%%D\_deps\usylibpp-src\.git" (
        echo [update-dependencies] Updating %%D\_deps\usylibpp-src...
        git -C "%%D\_deps\usylibpp-src" pull --ff-only origin main
        if errorlevel 1 goto :fail
    )
)

echo [update-dependencies] Done.
popd
endlocal
exit /b 0

:fail
popd
endlocal
exit /b 1
