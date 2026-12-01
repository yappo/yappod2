"""Durable writes shared by local-files pipeline stages."""

import hashlib
import json
import os
from pathlib import Path
from typing import Any, Mapping, Optional


class LocalFilesError(Exception):
    """Fatal configuration or pipeline error."""


class FileFailure(Exception):
    """A recoverable failure for one source file."""

    def __init__(self, code: str, message: str, extractor: Optional[str] = None):
        super().__init__(message)
        self.code = code
        self.message = message
        self.extractor = extractor


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    try:
        with path.open("rb") as source:
            for chunk in iter(lambda: source.read(1024 * 1024), b""):
                digest.update(chunk)
    except OSError as error:
        raise FileFailure("io_error", str(error)) from error
    return digest.hexdigest()


def write_manifest(path: Path, value: Mapping[str, Any]) -> None:
    data = (json.dumps(value, ensure_ascii=False, indent=2, sort_keys=True) + "\n").encode("utf-8")
    with path.open("wb") as output:
        output.write(data)
        output.flush()
        os.fsync(output.fileno())


def fsync_directory(path: Path) -> None:
    descriptor = os.open(path, os.O_RDONLY)
    try:
        os.fsync(descriptor)
    finally:
        os.close(descriptor)
