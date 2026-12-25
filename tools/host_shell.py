"""Run POSIX shell snippets and host compilers from Linux, macOS or Windows.

The camera side of this project is POSIX and the host-side contract tests run
real ``sh`` and ``gcc``. On Windows those live inside WSL, so every call goes
through ``wsl.exe``; on Linux and macOS the same call is a plain local process.
Tests use this module instead of hard-coding ``wsl.exe`` so a GitHub runner can
execute them unchanged.

``wsl_paths`` stays the single place that maps a host path to the path a WSL
process sees; this module only adds process launching on top of it.
"""
from __future__ import annotations

import os
from pathlib import Path
import shlex
import shutil
import subprocess

from wsl_paths import wsl_path

DEFAULT_DISTRO = 'Debian'
DEFAULT_USER = 'root'
_IS_WINDOWS = os.name == 'nt'


def use_wsl() -> bool:
    """True when shell and toolchain commands must be delegated to WSL."""
    return _IS_WINDOWS


def _distro() -> str:
    return os.environ.get('NX_HOST_WSL_DISTRO') or DEFAULT_DISTRO


def _user() -> str:
    return os.environ.get('NX_HOST_WSL_USER') or DEFAULT_USER


def host_path(path: str | os.PathLike[str]) -> str:
    """Return the path as the process running the command sees it."""
    return wsl_path(path, distro=_distro() if use_wsl() else None)


def _wsl_prefix() -> list[str]:
    return ['wsl.exe', '-d', _distro(), '-u', _user(), '-e']


def sh(script: str, *, check: bool = True, timeout: float | None = None,
       cwd: str | os.PathLike[str] | None = None) -> subprocess.CompletedProcess:
    """Run a POSIX shell script on stdin; returns bytes in stdout/stderr.

    The script is fed through ``sh -s`` so it never needs a temporary file and
    never depends on the caller's shell or quoting rules.
    """
    payload = script.replace('\r\n', '\n').encode('utf-8')
    if use_wsl():
        argv = _wsl_prefix() + ['sh', '-s']
        if cwd is not None:
            workdir = host_path(cwd)
            argv = _wsl_prefix() + ['sh', '-c', f'cd {shlex.quote(workdir)} && exec sh -s']
        workdir = os.fspath(cwd) if cwd is not None else None
    else:
        argv = ['/bin/sh', '-s']
        workdir = os.fspath(cwd) if cwd is not None else None
    return subprocess.run(argv, input=payload, capture_output=True,
                          check=check, cwd=workdir, timeout=timeout)


def run(argv: list[str], *, check: bool = True, timeout: float | None = None,
        cwd: str | os.PathLike[str] | None = None,
        capture: bool = True, text: bool = True,
        input_data: str | bytes | None = None) -> subprocess.CompletedProcess:
    """Run an already-split command line.

    Paths inside ``argv`` must already be in the form the target process
    expects; callers convert them with :func:`host_path`.
    """
    stream = {}
    if input_data is not None:
        # subprocess refuses bytes input when text mode is on, so the payload
        # decides the mode: str keeps text, bytes forces binary.
        if isinstance(input_data, str):
            stream['input'] = input_data.encode('utf-8')
        else:
            stream['input'] = input_data
        text = False
    if use_wsl():
        if cwd is not None:
            workdir = host_path(cwd)
            argv = _wsl_prefix() + ['sh', '-c', 'cd "$1" && shift && exec "$@"',
                                    'sh', workdir] + argv
        else:
            argv = _wsl_prefix() + argv
        return subprocess.run(argv, check=check, timeout=timeout,
                              capture_output=capture, text=text, **stream)
    return subprocess.run(argv, check=check, timeout=timeout, capture_output=capture,
                          text=text, cwd=os.fspath(cwd) if cwd is not None else None, **stream)


def toolchain(name: str) -> str | None:
    """Locate a compiler or utility inside the same environment ``sh`` uses."""
    probe = f'command -v {shlex.quote(name)} 2>/dev/null || true'
    res = sh(probe, check=False)
    found = res.stdout.decode('utf-8', 'replace').strip()
    if found:
        return found
    if not use_wsl():
        return shutil.which(name)
    return None


def popen(argv: list[str], **kwargs) -> subprocess.Popen:
    """Start a long-running command in the same environment ``run`` uses."""
    if use_wsl():
        cwd = kwargs.pop('cwd', None)
        if cwd is not None:
            workdir = host_path(cwd)
            argv = _wsl_prefix() + ['sh', '-c', 'cd "$1" && shift && exec "$@"',
                                    'sh', workdir] + argv
        else:
            argv = _wsl_prefix() + argv
    kwargs.setdefault('stdout', subprocess.PIPE)
    kwargs.setdefault('stderr', subprocess.PIPE)
    return subprocess.Popen(argv, **kwargs)


def compile_c(source: str | os.PathLike[str], output: str | os.PathLike[str], *,
              includes: tuple[str | os.PathLike[str], ...] = (),
              defines: tuple[str, ...] = (), extra: tuple[str, ...] = (),
              check: bool = True, timeout: float | None = None) -> subprocess.CompletedProcess:
    """Compile one C file with the repository's fixed warning set."""
    argv = ['gcc', '-std=gnu99', '-O2', '-Wall', '-Wextra', '-Werror']
    argv += [f'-D{value}' for value in defines]
    argv += [f'-I{host_path(path)}' for path in includes]
    argv += list(extra)
    argv += [host_path(source), '-o', host_path(output)]
    return run(argv, check=check, timeout=timeout)


def gcc_available() -> bool:
    return toolchain('gcc') is not None
