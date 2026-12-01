"""Recover local-files embeddings from per-batch journals and per-shard checkpoints."""

from __future__ import annotations

from contextlib import contextmanager
import json
import math
import os
import shutil
import tempfile
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Callable, Dict, Generator, Iterator, List, Mapping, Optional, Sequence

from local_files_storage import FileFailure, LocalFilesError, fsync_directory, sha256_file, write_manifest


@dataclass(frozen=True)
class EmbeddingInput:
    document_id: str
    ordinal: int
    text: str
    input_sha256: str


def validated_vector(value: Any, dimensions: int) -> List[float]:
    if not isinstance(value, list) or len(value) != dimensions:
        raise LocalFilesError(f"embedding vector must contain {dimensions} values")
    if any(
        not isinstance(item, (int, float))
        or isinstance(item, bool)
        or not math.isfinite(item)
        for item in value
    ):
        raise LocalFilesError("embedding vector contains a non-finite number")
    return [float(item) for item in value]


class EmbeddingJournal:
    def __init__(self, directory: Path, expected: Mapping[str, Any], dimensions: int):
        self.path = directory / "vectors.ndjson"
        self.dimensions = dimensions
        progress_path = directory / "progress.json"
        if directory.exists():
            try:
                progress = json.loads(progress_path.read_text(encoding="utf-8"))
            except (OSError, UnicodeDecodeError, json.JSONDecodeError) as error:
                raise LocalFilesError(f"cannot load embedding progress: {error}") from error
            if not isinstance(progress, dict) or any(
                progress.get(key) != value for key, value in expected.items()
            ):
                raise LocalFilesError("embedding progress configuration mismatch")
        else:
            directory.mkdir(parents=True)
            write_manifest(progress_path, expected)
            fsync_directory(directory)

    def resume(
        self,
        entries: Sequence[EmbeddingInput],
        batch_size: int,
        embed_batch: Callable[[Sequence[str]], Sequence[Sequence[float]]],
    ) -> None:
        completed = self._completed_count(entries)
        while completed < len(entries):
            batch = entries[completed:completed + batch_size]
            vectors = embed_batch([entry.text for entry in batch])
            if len(vectors) != len(batch):
                raise LocalFilesError("embedding count does not match passage count")
            self._append_batch(batch, vectors, completed)
            completed += len(batch)

    def _completed_count(self, entries: Sequence[EmbeddingInput]) -> int:
        if not self.path.exists():
            return 0
        completed = 0
        try:
            with self.path.open("r+b") as source:
                while True:
                    line_start = source.tell()
                    line = source.readline()
                    if not line:
                        break
                    if not line.endswith(b"\n"):
                        source.truncate(line_start)
                        source.flush()
                        os.fsync(source.fileno())
                        break
                    if completed >= len(entries):
                        raise LocalFilesError("embedding journal contains unexpected vectors")
                    try:
                        value = json.loads(line.decode("utf-8"))
                    except (UnicodeDecodeError, json.JSONDecodeError) as error:
                        raise LocalFilesError("embedding journal contains invalid JSON") from error
                    entry = entries[completed]
                    if (
                        not isinstance(value, dict)
                        or value.get("sequence") != completed
                        or value.get("document_id") != entry.document_id
                        or value.get("ordinal") != entry.ordinal
                        or value.get("input_sha256") != entry.input_sha256
                    ):
                        raise LocalFilesError("embedding journal does not match prepared passages")
                    validated_vector(value.get("vector"), self.dimensions)
                    completed += 1
        except OSError as error:
            raise LocalFilesError(f"cannot read embedding journal: {error}") from error
        return completed

    def _append_batch(
        self,
        entries: Sequence[EmbeddingInput],
        vectors: Sequence[Sequence[float]],
        start: int,
    ) -> None:
        records = []
        for offset, (entry, vector) in enumerate(zip(entries, vectors)):
            records.append(
                json.dumps(
                    {
                        "sequence": start + offset,
                        "document_id": entry.document_id,
                        "ordinal": entry.ordinal,
                        "input_sha256": entry.input_sha256,
                        "vector": list(vector),
                    },
                    ensure_ascii=False,
                    separators=(",", ":"),
                ).encode("utf-8") + b"\n"
            )
        try:
            with self.path.open("ab") as output:
                output.write(b"".join(records))
                output.flush()
                os.fsync(output.fileno())
            fsync_directory(self.path.parent)
        except OSError as error:
            raise LocalFilesError(f"cannot append embedding journal: {error}") from error

    def vectors(self) -> Generator[List[float], None, None]:
        try:
            with self.path.open("r", encoding="utf-8") as source:
                for line in source:
                    value = json.loads(line)
                    yield validated_vector(value.get("vector"), self.dimensions)
        except (OSError, UnicodeDecodeError, json.JSONDecodeError) as error:
            raise LocalFilesError(f"cannot finalize embedding journal: {error}") from error


def verify_checkpoint_shards(directory: Path, descriptors: Any) -> List[Path]:
    if not isinstance(descriptors, list) or not descriptors:
        raise LocalFilesError("embedding checkpoint has no output shards")
    paths: List[Path] = []
    for ordinal, descriptor in enumerate(descriptors, 1):
        name = f"documents-{ordinal:06d}.ndjson"
        if not isinstance(descriptor, dict) or descriptor.get("path") != name:
            raise LocalFilesError("embedding checkpoint shard order is invalid")
        path = directory / name
        expected_records = descriptor.get("record_count")
        expected_bytes = descriptor.get("file_bytes")
        expected_sha = descriptor.get("sha256")
        try:
            actual_bytes = path.stat().st_size
            with path.open("rb") as source:
                actual_records = 0
                for line in source:
                    if not line.strip():
                        raise LocalFilesError(f"empty NDJSON record in {name}")
                    actual_records += 1
            actual_sha = sha256_file(path)
        except (OSError, FileFailure) as error:
            raise LocalFilesError(f"cannot verify embedding checkpoint shard: {error}") from error
        if (
            actual_records != expected_records
            or actual_bytes != expected_bytes
            or actual_sha != expected_sha
        ):
            raise LocalFilesError(f"embedding checkpoint shard verification failed: {name}")
        paths.append(path)
    return paths


class InputCheckpoint:
    def __init__(self, work_dir: Path, ordinal: int):
        self.ordinal = ordinal
        self.directory = work_dir / f"input-{ordinal:06d}"
        self.progress_dir = work_dir / f".input-{ordinal:06d}.progress"

    def load(self, expected: Mapping[str, Any]) -> Optional[Dict[str, Any]]:
        if not self.directory.exists():
            return None
        try:
            checkpoint = json.loads((self.directory / "checkpoint.json").read_text(encoding="utf-8"))
        except (OSError, UnicodeDecodeError, json.JSONDecodeError) as error:
            raise LocalFilesError(f"cannot load embedding checkpoint: {error}") from error
        if not isinstance(checkpoint, dict) or any(
            checkpoint.get(key) != value for key, value in expected.items()
        ):
            raise LocalFilesError(
                f"embedding checkpoint configuration mismatch for input shard {self.ordinal}"
            )
        verify_checkpoint_shards(self.directory, checkpoint.get("output_shards"))
        return checkpoint

    @contextmanager
    def stage(self) -> Iterator[Path]:
        directory = Path(tempfile.mkdtemp(
            prefix=f".{self.directory.name}.finalize.", dir=self.directory.parent
        ))
        try:
            yield directory
        finally:
            shutil.rmtree(directory, ignore_errors=True)

    def publish(
        self,
        stage: Path,
        expected: Mapping[str, Any],
        document_count: int,
        passage_count: int,
        descriptors: List[Dict[str, Any]],
    ) -> Dict[str, Any]:
        checkpoint = dict(expected)
        checkpoint.update(
            document_count=document_count, passage_count=passage_count, output_shards=descriptors
        )
        write_manifest(stage / "checkpoint.json", checkpoint)
        fsync_directory(stage)
        os.replace(stage, self.directory)
        fsync_directory(self.directory.parent)
        shutil.rmtree(self.progress_dir, ignore_errors=True)
        return checkpoint


def input_checkpoints(work_dir: Path, shard_count: int) -> List[InputCheckpoint]:
    work_dir.mkdir(parents=True, exist_ok=True)
    checkpoints = [InputCheckpoint(work_dir, i) for i in range(1, shard_count + 1)]
    expected = {checkpoint.directory.name for checkpoint in checkpoints}
    for path in work_dir.iterdir():
        if path.is_dir() and path.name.startswith("input-") and path.name not in expected:
            raise LocalFilesError("embedding checkpoint contains unexpected input shards")
    return checkpoints
