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
              pkgsCross.aarch64-multiplatform.buildPackages.gcc
              qemu
              cmake
              ninja
              clang
              clang-tools
              gdb
              python3
              git
              pkg-config
              dosfstools
              exfatprogs
              e2fsprogs
              mtools
              gptfdisk
              hfsprogs
              fuse3
            ];

            shellHook = ''
              export PS1="[atlas] \w $ "
            '';
          };

          # Slim shell used by CI for ARM/AArch64 cross-compilation and footprint checks.
          arm = pkgs.mkShell {
            name = "atlas-arm";

            packages = with pkgs; [
              gcc-arm-embedded
              pkgsCross.aarch64-multiplatform.buildPackages.gcc
              cmake
              ninja
              python3
            ];
          };
        } // pkgs.lib.optionalAttrs (system == "x86_64-linux" || system == "i686-linux") {
          # 32-bit x86 shell for Eclipse ThreadX Linux POSIX port (`ports/linux/gnu`).
          threadx = pkgs.mkShellNoCC {
            name = "atlas-threadx";

            packages = [
              pkgs.pkgsi686Linux.gcc
              pkgs.cmake
              pkgs.ninja
              pkgs.git
              pkgs.python3
            ];
          };
        };
      }
    );
}
