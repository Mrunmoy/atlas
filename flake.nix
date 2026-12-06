# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
{
  description = "atlas: Modular OS-independent C++20 embedded storage subsystem";

  inputs = {
    nixpkgs.url = "github:NixOS/nixpkgs/nixos-24.05";
    flake-utils.url = "github:numtide/flake-utils";
  };

  outputs = { self, nixpkgs, flake-utils }:
    flake-utils.lib.eachDefaultSystem (system:
      let
        pkgs = import nixpkgs { inherit system; };
      in
      {
        devShells = {
          # Full developer shell (host C++20, sanitizers, fuzzing, FS interop tools, ARM cross-compile).
          default = pkgs.mkShell {
            name = "atlas";

            packages = with pkgs; [
              gcc-arm-embedded
              cmake
              ninja
              clang
              clang-tools
              gdb
              python3
              git
              pkg-config
              dosfstools
              mtools
              gptfdisk
              fuse3
            ];

            shellHook = ''
              export PS1="[atlas] \w $ "
            '';
          };

          # Slim shell used by CI for ARM Cortex-M/A cross-compilation and footprint checks.
          arm = pkgs.mkShell {
            name = "atlas-arm";

            packages = with pkgs; [
              gcc-arm-embedded
              cmake
              ninja
              python3
            ];
          };
        };
      }
    );
}
