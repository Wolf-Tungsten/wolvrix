from __future__ import annotations

from dataclasses import dataclass
import sys
from typing import Any

from . import _wolvrix as _native
from .adapters import adapt_session_value

__all__ = [
    "OpaqueValue",
    "Session",
    "format_diagnostics",
    "list_passes",
    "print_diagnostics",
]


@dataclass(frozen=True)
class OpaqueValue:
    key: str
    kind: str

    def __repr__(self) -> str:
        return f"OpaqueValue(key={self.key!r}, kind={self.kind!r})"


class Session:
    def __init__(self) -> None:
        self._capsule = _native.create_session()
        self._diagnostics_print_min_level = "warning"
        self._diagnostics_raise_min_level = "error"
        self._log_level = "warn"
        self._history: list[dict[str, Any]] = []

    def __enter__(self) -> "Session":
        self._ensure_open()
        return self

    def __exit__(self, exc_type, exc, tb) -> None:
        self.close()

    def close(self) -> None:
        if self._capsule is None:
            return
        _native.session_close(self._capsule)
        self._capsule = None

    def __contains__(self, key: str) -> bool:
        self._ensure_open()
        return bool(_native.session_contains(self._capsule, key))

    def keys(self, prefix: str | None = None, kind: str | None = None) -> list[str]:
        self._ensure_open()
        return list(_native.session_keys(self._capsule, prefix=prefix, kind=kind))

    def kind(self, key: str) -> str:
        self._ensure_open()
        return str(_native.session_kind(self._capsule, key))

    def get(self, key: str):
        self._ensure_open()
        storage, kind, payload = _native.session_get_value(self._capsule, key)
        adapted = adapt_session_value(self, key=key, storage=storage, kind=kind, payload=payload)
        if adapted is not None:
            return adapted
        if storage == "python":
            return payload
        return OpaqueValue(key=key, kind=kind)

    def put(self, key: str, value, *, kind: str, replace: bool = False) -> None:
        self._ensure_open()
        if isinstance(value, OpaqueValue):
            raise TypeError("opaque session values cannot be re-put from Python; use copy/rename instead")
        _native.session_put_python(self._capsule, key=key, value=value, kind=kind, replace=replace)

    def delete(self, key: str) -> None:
        self._ensure_open()
        _native.session_delete(self._capsule, key)

    def rename(self, src: str, dst: str, *, replace: bool = False) -> None:
        self._ensure_open()
        _native.session_rename(self._capsule, src=src, dst=dst, replace=replace)

    def copy(self, src: str, dst: str, *, replace: bool = False) -> None:
        self._ensure_open()
        _native.session_copy(self._capsule, src=src, dst=dst, replace=replace)

    @property
    def diagnostics_print_min_level(self) -> str:
        return self._diagnostics_print_min_level

    @diagnostics_print_min_level.setter
    def diagnostics_print_min_level(self, level: str) -> None:
        self._diagnostics_print_min_level = _normalize_diagnostics_print_min_level(level)

    @property
    def diagnostics_raise_min_level(self) -> str:
        return self._diagnostics_raise_min_level

    @diagnostics_raise_min_level.setter
    def diagnostics_raise_min_level(self, level: str) -> None:
        self._diagnostics_raise_min_level = _normalize_diagnostics_raise_min_level(level)

    @property
    def log_level(self) -> str:
        return self._log_level

    @log_level.setter
    def log_level(self, level: str) -> None:
        self._log_level = _normalize_log_level(level)

    def history(self) -> list[dict]:
        return [dict(item) for item in self._history]

    def format_diagnostics(self, diagnostics: list[dict], *, min_level: str = "debug") -> str:
        return format_diagnostics(diagnostics, min_level=min_level)

    def print_diagnostics(self, diagnostics: list[dict], *, min_level: str = "debug", file=None) -> None:
        print_diagnostics(diagnostics, min_level=min_level, file=file)

    def read_sv(
        self,
        path: str | None,
        *,
        out_design: str = "design.main",
        slang_args: list[str] | None = None,
        replace: bool = False,
    ) -> list[dict]:
        self._ensure_open()
        success, diagnostics = _native.session_read_sv(
            self._capsule,
            path=path,
            out_design=out_design,
            slang_args=slang_args or [],
            replace=replace,
            log_level=self._log_level,
        )
        return self._complete_action(
            "read_sv",
            diagnostics,
            success=bool(success),
            out_design=out_design,
            path=path,
        )

    def read_sources(
        self,
        sources: list[dict],
        *,
        tops: list[str] | None = None,
        input_root: str = "",
        slang_args: list[str] | None = None,
        firrtl_options: dict | None = None,
        external_bindings: list[dict] | None = None,
        out_design: str = "design.main",
        replace: bool = False,
        pipeline: str = "ingest",
    ) -> list[dict]:
        self._ensure_open()
        success, diagnostics = _native.session_read_sources(
            self._capsule, sources=sources, out_design=out_design,
            tops=tops or [], input_root=input_root, slang_args=slang_args or [],
            firrtl_options=firrtl_options or {}, external_bindings=external_bindings or [],
            replace=replace, log_level=self._log_level,
            **({"pipeline": pipeline} if pipeline != "ingest" else {}),
        )
        return self._complete_action(
            "read_sources", diagnostics, success=bool(success), out_design=out_design,
        )

    def read_firrtl(
        self,
        path: str,
        *,
        sv_sources: list[str] | None = None,
        tops: list[str] | None = None,
        input_root: str = "",
        slang_args: list[str] | None = None,
        firrtl_options: dict | None = None,
        external_bindings: list[dict] | None = None,
        out_design: str = "design.main",
        replace: bool = False,
        pipeline: str = "ingest",
    ) -> list[dict]:
        self._ensure_open()
        success, diagnostics = _native.session_read_firrtl(
            self._capsule, path=path, out_design=out_design, sv_sources=sv_sources or [],
            tops=tops or [], input_root=input_root, slang_args=slang_args or [],
            firrtl_options=firrtl_options or {}, external_bindings=external_bindings or [],
            replace=replace, log_level=self._log_level,
            **({"pipeline": pipeline} if pipeline != "ingest" else {}),
        )
        return self._complete_action(
            "read_firrtl", diagnostics, success=bool(success), out_design=out_design, path=path,
        )

    def read_json_file(
        self,
        path: str,
        *,
        out_design: str = "design.main",
        replace: bool = False,
    ) -> list[dict]:
        self._ensure_open()
        success, diagnostics = _native.session_read_json_file(
            self._capsule,
            path=path,
            out_design=out_design,
            replace=replace,
        )
        return self._complete_action(
            "read_json_file",
            diagnostics,
            success=bool(success),
            out_design=out_design,
            path=path,
        )

    def load_json_text(
        self,
        text: str,
        *,
        out_design: str = "design.main",
        replace: bool = False,
    ) -> list[dict]:
        self._ensure_open()
        success, diagnostics = _native.session_load_json_text(
            self._capsule,
            text=text,
            out_design=out_design,
            replace=replace,
        )
        return self._complete_action(
            "load_json_text",
            diagnostics,
            success=bool(success),
            out_design=out_design,
        )

    def clone_design(self, *, design: str, out_design: str, replace: bool = False) -> list[dict]:
        self._ensure_open()
        success, diagnostics = _native.session_clone_design(
            self._capsule,
            design=design,
            out_design=out_design,
            replace=replace,
        )
        return self._complete_action(
            "clone_design",
            diagnostics,
            success=bool(success),
            design=design,
            out_design=out_design,
        )

    def run_pass(
        self,
        name: str,
        *,
        design: str,
        args: list[str] | None = None,
        dryrun: bool = False,
        keep_declared_symbols: bool | None = None,
        timing_output: str | None = None,
        stage_event_fd: int | None = None,
        stage_event_run_id: str | None = None,
        stage_event_instance: str | None = None,
        stage_event_boundary: str | None = None,
        **named_args,
    ) -> list[dict]:
        self._ensure_open()
        canonical_name, pass_args = _compile_run_pass(name, args or [], named_args)
        if keep_declared_symbols is None:
            keep_declared_symbols = canonical_name not in {
                "dead-code-elim", "split-static-array", "expr-opt", "used-bits", "split-nodes",
                "constant-analysis", "alias-analysis", "pattern-detect", "common-expr"
            }
        stage_events = {} if stage_event_fd is None else {
            "stage_event_fd": stage_event_fd,
            "stage_event_run_id": stage_event_run_id,
            "stage_event_instance": stage_event_instance,
            "stage_event_boundary": stage_event_boundary,
        }
        success, changed, diagnostics = _native.session_run_pass(
            self._capsule,
            name=canonical_name,
            design=design,
            args=pass_args,
            dryrun=dryrun,
            log_level=self._log_level,
            keep_declared_symbols=bool(keep_declared_symbols),
            timing_output=timing_output,
            **stage_events,
        )
        return self._complete_action(
            "run_pass",
            diagnostics,
            success=bool(success),
            changed=bool(changed),
            name=canonical_name,
            design=design,
            dryrun=dryrun,
        )

    def store_json(
        self,
        *,
        design: str,
        output: str,
        mode: str = "pretty-compact",
        top: list[str] | None = None,
        emit_def_users: bool = False,
        emit_source_locations: bool = False,
    ) -> list[dict]:
        self._ensure_open()
        success, diagnostics = _native.session_store_json(
            self._capsule,
            design=design,
            output=output,
            mode=mode,
            top=top or [],
            emit_def_users=bool(emit_def_users),
            emit_source_locations=bool(emit_source_locations),
        )
        return self._complete_action(
            "store_json",
            diagnostics,
            success=bool(success),
            design=design,
            output=output,
        )

    def store_text(
        self,
        *,
        design: str,
        output: str,
        top: list[str] | None = None,
    ) -> list[dict]:
        """Export readable GRH entities, provenance, partitions and the current GrhSIM schedule."""
        self._ensure_open()
        success, diagnostics = _native.session_store_text(
            self._capsule,
            design=design,
            output=output,
            top=top or [],
        )
        return self._complete_action(
            "store_text",
            diagnostics,
            success=bool(success),
            design=design,
            output=output,
        )

    def emit_sv(
        self,
        *,
        design: str,
        output: str,
        top: list[str] | None = None,
        split_modules: bool = False,
        **named_args,
    ) -> list[dict]:
        self._ensure_open()
        _compile_emit_sv_kwargs(named_args)
        success, diagnostics = _native.session_emit_sv(
            self._capsule,
            design=design,
            output=output,
            top=top or [],
            split_modules=split_modules,
        )
        return self._complete_action(
            "emit_sv",
            diagnostics,
            success=bool(success),
            design=design,
            output=output,
        )

    def graph_metadata(self, *, design: str, top: str | None = None) -> dict:
        """Read the graph's serializable metadata, without copying its entities."""
        self._ensure_open()
        return _native.session_graph_metadata(self._capsule, design=design, top=top)

    def semantic_stats(self, *, design: str) -> dict:
        """Count Path/Node objects, actual op memberships, unique op coverage and empty Nodes."""
        self._ensure_open()
        return _native.session_semantic_stats(self._capsule, design=design)

    def semantic_validate(self, *, design: str) -> dict:
        """Validate SemanticTree paths, named leaves and bidirectional op/anchor memberships."""
        self._ensure_open()
        return _native.session_semantic_validate(self._capsule, design=design)

    def semantic_graphs(self, *, design: str) -> list[str]:
        """List the modules that have a SemanticTree."""
        self._ensure_open()
        return _native.session_semantic_graphs(self._capsule, design=design)

    def semantic_snapshot(self, *, design: str, output: str, top: str | None = None,
                          stage: str = "snapshot", detail_node_ids: list[int] | None = None,
                          emit_serialization_id_map: bool = False, export_state_actions: bool = False,
                          rhs_only: bool = False,
                          rhs_names: str | None = None, origins_only: bool = False) -> dict:
        """Export a static inventory, RHS signatures, or initial Node origin JSONL."""
        self._ensure_open()
        return _native.session_semantic_snapshot(self._capsule, design=design, output=output, top=top,
                                                 stage=stage, detail_node_ids=detail_node_ids,
                                                 emit_serialization_id_map=emit_serialization_id_map,
                                                 export_state_actions=export_state_actions,
                                                 rhs_only=rhs_only, rhs_names=rhs_names,
                                                 **({'origins_only': True} if origins_only else {}))

    def semantic_state_actions(self, *, design: str, path: str, top: str | None = None,
                               stage: str = "snapshot") -> dict:
        """Export only live state declarations and their read/write actions."""
        self._ensure_open()
        return _native.session_semantic_state_actions(self._capsule, design=design, path=path,
                                                       top=top, stage=stage)

    def semantic_exchange_start(self, *, design: str, output: str, top: str | None = None,
                                stage: str = "flatten", pass_name: str = "comb-loop-elim,split-static-array",
                                input_sha256: str = "", validate_at_finish: bool = True,
                                pass_instance: str = "", connection_evidence_at_finish: bool = False,
                                diagnostic_operation_removal_only: bool = False) -> dict:
        """Capture native before inventory and record actual pass edits until finish."""
        self._ensure_open()
        return _native.session_semantic_exchange_start(self._capsule, design=design, output=output,
            top=top, stage=stage, pass_name=pass_name, input_sha256=input_sha256,
            validate_at_finish=validate_at_finish, pass_instance=pass_instance,
            connection_evidence_at_finish=connection_evidence_at_finish,
            diagnostic_operation_removal_only=diagnostic_operation_removal_only)

    def semantic_exchange_finish(self, *, design: str, top: str | None = None,
                                 stage: str = "split-static-array") -> dict:
        """Write native after inventory and the independently replayable evolution TSV."""
        self._ensure_open()
        return _native.session_semantic_exchange_finish(self._capsule, design=design, top=top, stage=stage)

    def emit_grhsim_cpu_st_cpp(
        self,
        *,
        design: str,
        output: str,
        top: list[str] | None = None,
        max_function_lines: int = 1024,
        max_tu_bytes: int = 1024 * 1024,
        max_round: int = 100000,
        waveform: bool = False,
        trace_underscore_values: bool = False,
        execution_counters: bool = False,
        max_output_file_bytes: int = 4 * 1024 * 1024 * 1024,
        shadow_commit: bool = True,
        inline_supernodes: bool = True,
        branchless_publications: bool = True,
        private_mux_regions: bool = True,
        compact_boundaries: bool = True,
        private_mux_threshold: int = 5,
        inspection_artifacts: bool = True,
        split_sibling_marking: bool = False,
        sparse_commit_words: str = "",
        hoist_commit_word_enable: bool = False,
        sparse_compute_bytes: str = "",
        group_commit_events: bool = False,
        guard_compute_batches: bool = False,
        unroll_sibling_marking: bool = False,
        precise_scalar_shadows: bool = False,
        restore_consumed_sibling_bit: bool = False,
        guard_write_arguments: bool = False,
        inline_compute_segment_bytes: int = 0,
        nested_private_mux_regions: bool = False,
        guard_inline_compute_words: bool = False,
        commit_dirty_hints: bool = False,
        dense_next_arrays: bool = False,
        sparse_next_commit: bool = False,
        compact_supernode_expressions: bool = False,
        compact_next_arrays: bool = False,
        compact_compute_dispatch: bool = False,
        group_scalar_next: bool = False,
        fuse_private_mux_regions: bool = False,
        small_next_array_bytes: int = 0,
        bitmap_next_array_rows: bool = False,
        prioritize_array_writers: bool = False,
        align_array_writer_chunks: bool = False,
        sparse_compute_words: bool = False,
        compute_inline_max_lines: int | None = None,
    ) -> list[dict]:
        """Emit readable C++ for the partitioned design with this session's CommitSchedule."""
        self._ensure_open()
        if not isinstance(max_output_file_bytes, int) or not 0 < max_output_file_bytes < 2**64:
            raise ValueError("max_output_file_bytes must be a positive uint64")
        if not isinstance(private_mux_threshold, int) or not 0 <= private_mux_threshold < 2**31:
            raise ValueError("private_mux_threshold must be a nonnegative int32")
        if not isinstance(inline_compute_segment_bytes, int) or not 0 <= inline_compute_segment_bytes < 2**64:
            raise ValueError("inline_compute_segment_bytes must be a uint64")
        if not isinstance(small_next_array_bytes, int) or not 0 <= small_next_array_bytes < 2**64:
            raise ValueError("small_next_array_bytes must be a uint64")
        inline_limit = {}
        if compute_inline_max_lines is not None:
            if not isinstance(compute_inline_max_lines, int) or not 0 <= compute_inline_max_lines < 2**31:
                raise ValueError("compute_inline_max_lines must be a nonnegative int32")
            inline_limit["compute_inline_max_lines"] = compute_inline_max_lines
        success, diagnostics = _native.session_emit_grhsim_cpu_st_cpp(
            self._capsule, design=design, output=output, top=top or [],
            max_function_lines=max_function_lines, max_tu_bytes=max_tu_bytes,
            max_round=max_round, waveform=bool(waveform),
            trace_underscore_values=bool(trace_underscore_values),
            execution_counters=bool(execution_counters),
            max_output_file_bytes=max_output_file_bytes,
            shadow_commit=shadow_commit, inline_supernodes=inline_supernodes,
            branchless_publications=branchless_publications, private_mux_regions=private_mux_regions,
            compact_boundaries=compact_boundaries, private_mux_threshold=private_mux_threshold,
            inspection_artifacts=inspection_artifacts,
            split_sibling_marking=split_sibling_marking, sparse_commit_words=sparse_commit_words,
            hoist_commit_word_enable=hoist_commit_word_enable,
            sparse_compute_bytes=sparse_compute_bytes,
            group_commit_events=group_commit_events,
            guard_compute_batches=guard_compute_batches,
            unroll_sibling_marking=unroll_sibling_marking,
            precise_scalar_shadows=precise_scalar_shadows,
            restore_consumed_sibling_bit=restore_consumed_sibling_bit,
            guard_write_arguments=guard_write_arguments,
            inline_compute_segment_bytes=inline_compute_segment_bytes,
            nested_private_mux_regions=nested_private_mux_regions,
            guard_inline_compute_words=guard_inline_compute_words,
            commit_dirty_hints=commit_dirty_hints,
            dense_next_arrays=dense_next_arrays,
            sparse_next_commit=sparse_next_commit,
            compact_supernode_expressions=compact_supernode_expressions,
            compact_next_arrays=compact_next_arrays,
            compact_compute_dispatch=compact_compute_dispatch,
            group_scalar_next=group_scalar_next,
            fuse_private_mux_regions=fuse_private_mux_regions,
            small_next_array_bytes=small_next_array_bytes,
            bitmap_next_array_rows=bitmap_next_array_rows,
            prioritize_array_writers=prioritize_array_writers,
            align_array_writer_chunks=align_array_writer_chunks,
            sparse_compute_words=sparse_compute_words,
            **inline_limit,
        )
        return self._complete_action(
            "emit_grhsim_cpu_st_cpp", diagnostics, success=bool(success),
            design=design, output=output,
        )

    def emit_grhsim_single_clock_cpu_st_cpp(
        self, *, design: str, output: str, top: list[str] | None = None, **options,
    ) -> list[dict]:
        """Emit C++ from the single-clock activity partition and its NEXT layout."""
        self._ensure_open()
        success, diagnostics = _native.session_emit_grhsim_single_clock_cpu_st_cpp(
            self._capsule, design=design, output=output, top=top or [], **options)
        return self._complete_action("emit_grhsim_single_clock_cpu_st_cpp", diagnostics,
                                     success=bool(success), design=design, output=output)

    def emit_verilator_repcut_package(
        self,
        *,
        design: str,
        output: str,
        top: list[str] | None = None,
        **named_args,
    ) -> list[dict]:
        self._ensure_open()
        _compile_emit_verilator_repcut_package_kwargs(named_args)
        success, diagnostics = _native.session_emit_verilator_repcut_package(
            self._capsule,
            design=design,
            output=output,
            top=top or [],
        )
        return self._complete_action(
            "emit_verilator_repcut_package",
            diagnostics,
            success=bool(success),
            design=design,
            output=output,
        )

    def _complete_action(self, action: str, diagnostics: list[dict], *, success: bool, **details) -> list[dict]:
        result = list(diagnostics or [])
        entry = {"action": action, "success": bool(success), "diagnostics": result}
        entry.update(details)
        self._history.append(entry)
        if not success and not result:
            exc = RuntimeError(f"{action} failed")
            setattr(exc, "diagnostics", result)
            raise exc
        if result:
            print_diagnostics(result, min_level=self._diagnostics_print_min_level)
        if _should_raise(result, self._diagnostics_raise_min_level):
            _raise_with_diagnostics(result)
        return result

    def _ensure_open(self) -> None:
        if self._capsule is None:
            raise RuntimeError("session is closed")


def list_passes() -> list[str]:
    return list(_native.list_passes())


def _run_pass_batch(
    sessions,
    name: str,
    *,
    design: str,
    timing_output: str,
    stage_events: str,
    run_id: str,
    logical_instance: str,
    keep_declared_symbols: bool = False,
    **named_args,
) -> list[dict]:
    members = list(sessions)
    if not 1 <= len(members) <= 256:
        raise ValueError("F33 batch requires 1..256 sessions")
    if any(not isinstance(member, Session) for member in members):
        raise TypeError("F33 batch members must be Session objects")
    if len({id(member) for member in members}) != len(members):
        raise ValueError("F33 batch sessions must be distinct")
    for member in members:
        member._ensure_open()
    if len({id(member._capsule) for member in members}) != len(members):
        raise ValueError("F33 batch native sessions must be distinct")
    canonical_name, pass_args = _compile_run_pass(name, [], named_args)
    expected = {
        "constant-analysis": ("constant-analysis#0",),
        "alias-analysis": ("alias-analysis#0",),
        "pattern-detect": ("pattern-detect#0",),
        "common-expr": ("common-expr#0",),
        "dead-code-elim": ("dead-code-elim#2", "dead-code-elim#3"),
    }
    if logical_instance not in expected.get(canonical_name, ()):
        raise ValueError("batch pass and logical_instance do not match")
    if any(not isinstance(value, str) or not value for value in
           (design, timing_output, stage_events, run_id)):
        raise ValueError("F33 batch design and evidence identities must be non-empty strings")
    if timing_output == stage_events:
        raise ValueError("F33 batch timing and event paths must differ")
    if type(keep_declared_symbols) is not bool:
        raise TypeError("keep_declared_symbols must be bool")
    log_level = members[0]._log_level
    if any(member._log_level != log_level for member in members):
        raise ValueError("F33 batch sessions must use the same log level")
    success, changed, diagnostics = _native.session_run_pass_batch(
        [member._capsule for member in members], canonical_name, design,
        args=pass_args, keep_declared_symbols=keep_declared_symbols,
        log_level=log_level, timing_output=timing_output, stage_events=stage_events,
        run_id=run_id, logical_instance=logical_instance,
    )
    result = list(diagnostics or [])
    result.append({"action": "run_pass_batch", "success": bool(success), "changed": bool(changed),
                   "name": canonical_name, "design": design, "batch_count": len(members)})
    return result


def _compile_run_pass(name: str, args: list[str], named: dict[str, Any]) -> tuple[str, list[str]]:
    canonical_name = _canonical_pass_name(name)
    compiled = list(args)
    if canonical_name == "hier-flatten":
        compiled.extend(_compile_hier_flatten_kwargs(named))
    elif canonical_name == "alias-analysis":
        local = dict(named)
        for key in ("top", "trace_alias_migrations", "trace_input_sha256"):
            value = local.pop(key, None)
            if value is not None:
                compiled.append(f"-{key.replace('_', '-')}={value}")
        _ensure_no_extra_named(canonical_name, local)
    elif canonical_name in _GRHSIM_PASS_OPTIONS:
        allowed = _GRHSIM_PASS_OPTIONS[canonical_name]
        local = dict(named)
        for key in allowed:
            value = local.pop(key, None)
            if value is not None:
                text = str(int(value)) if isinstance(value, bool) else str(value)
                compiled.append(f"-{key.replace('_', '-')}={text}")
        _ensure_no_extra_named(canonical_name, local)
    elif canonical_name == "comb-loop-elim":
        compiled.extend(_compile_comb_loop_elim_kwargs(named))
    elif canonical_name == "split-static-array":
        local = dict(named)
        for key in ("trace_semantic_nodes", "trace_node_evolution", "trace_input_sha256", "trace_source_endpoints"):
            value = local.pop(key, None)
            if value is not None:
                compiled.extend(["-" + key.replace("_", "-"),
                                 str(int(value)) if isinstance(value, bool) else str(value)])
        _ensure_no_extra_named(canonical_name, local)
    elif canonical_name == "dead-code-elim":
        local = dict(named)
        value = local.pop("drop_disabled_firrtl_assertions", None)
        if value is not None:
            if type(value) is not bool:
                raise TypeError("drop_disabled_firrtl_assertions must be bool")
            if value:
                compiled.append("-drop-disabled-firrtl-assertions")
        _ensure_no_extra_named(canonical_name, local)
    elif canonical_name == "simplify":
        compiled.extend(_compile_simplify_kwargs(named))
    elif canonical_name in ("register-write-normalize", "mux-tree-fold"):
        local = dict(named)
        key = "semantics" if canonical_name == "register-write-normalize" else "guarded_writes"
        mode = _pop_named(local, key, None)
        if mode is not None:
            compiled.append(f"-{'semantics' if key == 'semantics' else 'guarded-writes'}={mode}")
        _ensure_no_extra_named(canonical_name, local)
    elif canonical_name == "stats":
        compiled.extend(_compile_stats_kwargs(named))
    elif canonical_name == "repcut":
        compiled.extend(_compile_repcut_kwargs(named))
    elif canonical_name == "activity-schedule":
        compiled.extend(_compile_activity_schedule_kwargs(named))
    elif named:
        keys = ", ".join(sorted(named))
        raise TypeError(f"{name} does not accept named pass parameters: {keys}")
    return canonical_name, compiled


_GRHSIM_PASS_OPTIONS = {
    "event-exemption": ("top", "clock", "reset"),
    "event-free-activity-partition": ("top", "max_supernode_nodes", "merge_when_size", "merge_trace",
                                      "isolate_rising_calls", "group_next_state", "change_driven_system_tasks"),
    "grh-to-grhsim": ("top", "logic_domain"),
    "split-event-output": ("top",),
    "split-compute-commit": ("top",),
    "activity-partition": ("top", "max_supernode_nodes", "merge_when_size", "merge_trace"),
    "expr-opt": ("top", "semantics"),
    "used-bits": ("top", "semantics"),
    "split-nodes": ("top", "semantics"),
    "constant-analysis": ("top", "semantics"),
    "alias-analysis": ("top", "trace_alias_migrations", "trace_input_sha256"),
    "pattern-detect": ("top", "semantics"),
    "common-expr": ("top",),
}


def _canonical_pass_name(name: str) -> str:
    value = str(name).strip()
    return value.lower().replace("_", "-")


def _pop_named(mapping: dict[str, Any], key: str, default: Any = None) -> Any:
    if key in mapping:
        return mapping.pop(key)
    return default


def _ensure_no_extra_named(pass_name: str, named: dict[str, Any]) -> None:
    if not named:
        return
    keys = ", ".join(sorted(named))
    raise TypeError(f"{pass_name} got unexpected named parameters: {keys}")


def _compile_hier_flatten_kwargs(named: dict[str, Any]) -> list[str]:
    local = dict(named)
    out: list[str] = []
    if _pop_named(local, "preserve_modules", False):
        out.append("-preserve-modules")
    sym_protect = _pop_named(local, "sym_protect", None)
    if sym_protect is not None:
        out.extend(["-sym-protect", str(sym_protect)])
    _ensure_no_extra_named("hier-flatten", local)
    return out


def _compile_comb_loop_elim_kwargs(named: dict[str, Any]) -> list[str]:
    local = dict(named)
    out: list[str] = []
    max_analysis_nodes = _pop_named(local, "max_analysis_nodes", None)
    if max_analysis_nodes is not None:
        out.extend(["-max-analysis-nodes", str(max_analysis_nodes)])
    num_threads = _pop_named(local, "num_threads", None)
    if num_threads is not None:
        out.extend(["-num-threads", str(num_threads)])
    fix_false_loops = _pop_named(local, "fix_false_loops", None)
    if fix_false_loops is True:
        out.append("-fix-false-loops")
    elif fix_false_loops is False:
        out.append("-no-fix-false-loops")
    max_fix_iterations = _pop_named(local, "max_fix_iterations", None)
    if max_fix_iterations is not None:
        out.extend(["-max-fix-iterations", str(max_fix_iterations)])
    enable_array_fragmentation = _pop_named(local, "enable_array_fragmentation", None)
    if enable_array_fragmentation is True:
        out.append("-enable-array-fragmentation")
    elif enable_array_fragmentation is False:
        out.append("-no-array-fragmentation")
    max_fragments_per_value = _pop_named(local, "max_fragments_per_value", None)
    if max_fragments_per_value is not None:
        out.extend(["-max-fragments-per-value", str(max_fragments_per_value)])
    fix_dynamic_array_loops = _pop_named(local, "fix_dynamic_array_loops", None)
    if fix_dynamic_array_loops is True:
        out.append("-fix-dynamic-array-loops")
    elif fix_dynamic_array_loops is False:
        out.append("-no-fix-dynamic-array-loops")
    if _pop_named(local, "fail_on_true_loop", False):
        out.append("-fail-on-true-loop")
    output_key = _pop_named(local, "out_comb_loop_report", None)
    if output_key is not None:
        out.extend(["-output-key", str(output_key)])
    fragment_map_path = _pop_named(local, "fragment_map_path", None)
    if fragment_map_path is not None:
        out.extend(["-fragment-map-path", str(fragment_map_path)])
    for key in ("trace_semantic_nodes", "trace_input_sha256"):
        value = _pop_named(local, key, None)
        if value is not None:
            out.extend(["-" + key.replace("_", "-"), str(value)])
    _ensure_no_extra_named("comb-loop-elim", local)
    return out


def _compile_simplify_kwargs(named: dict[str, Any]) -> list[str]:
    local = dict(named)
    out: list[str] = []
    max_iter = _pop_named(local, "max_iter", None)
    if max_iter is not None:
        out.extend(["-max-iter", str(max_iter)])
    x_fold = _pop_named(local, "x_fold", None)
    if x_fold is not None:
        out.extend(["-x-fold", str(x_fold)])
    semantics = _pop_named(local, "semantics", None)
    if semantics is not None:
        out.extend(["-semantics", str(semantics)])
    _ensure_no_extra_named("simplify", local)
    return out


def _compile_stats_kwargs(named: dict[str, Any]) -> list[str]:
    local = dict(named)
    out: list[str] = []
    stats_key = _pop_named(local, "out_stats", None)
    if stats_key is not None:
        out.extend(["-output-key", str(stats_key)])
    _ensure_no_extra_named("stats", local)
    return out


def _compile_repcut_kwargs(named: dict[str, Any]) -> list[str]:
    local = dict(named)
    out: list[str] = []
    path = _pop_named(local, "path", None)
    if path is not None:
        out.extend(["-path", str(path)])
    partition_count = _pop_named(local, "partition_count", None)
    if partition_count is not None:
        out.extend(["-partition-count", str(partition_count)])
    imbalance_factor = _pop_named(local, "imbalance_factor", None)
    if imbalance_factor is not None:
        out.extend(["-imbalance-factor", str(imbalance_factor)])
    work_dir = _pop_named(local, "work_dir", None)
    if work_dir is not None:
        out.extend(["-work-dir", str(work_dir)])
    partitioner = _pop_named(local, "partitioner", None)
    if partitioner is not None:
        out.extend(["-partitioner", str(partitioner)])
    preset = _pop_named(local, "mtkahypar_preset", None)
    if preset is not None:
        out.extend(["-mtkahypar-preset", str(preset)])
    threads = _pop_named(local, "mtkahypar_threads", None)
    if threads is not None:
        out.extend(["-mtkahypar-threads", str(threads)])
    keep_intermediate_files = _pop_named(local, "keep_intermediate_files", None)
    if keep_intermediate_files:
        out.append("-keep-intermediate-files")
    _ensure_no_extra_named("repcut", local)
    return out


def _compile_activity_schedule_kwargs(named: dict[str, Any]) -> list[str]:
    local = dict(named)
    out: list[str] = []

    string_options = [
        ("path", "-path"),
        ("export_compute_dag", "-export-compute-dag"),
        ("final_topo_policy", "-final-topo-policy"),
    ]
    size_options = [
        ("max_op_in_compute_supernode", "-max-op-in-compute-supernode"),
        ("max_op_in_compute_node", "-max-op-in-compute-node"),
        ("max_op_in_commit_supernode", "-max-op-in-commit-supernode"),
        ("split_oversize_compute_node_max_ops", "-split-oversize-compute-node-max-ops"),
    ]
    bool_options = [
        ("enable_coarsen", "-enable-coarsen"),
        ("enable_chain_merge", "-enable-chain-merge"),
        ("commit_guard_event_buckets", "-commit-guard-event-buckets"),
        ("split_oversize_compute_nodes", "-split-oversize-compute-nodes"),
        ("declared_value_compute_node_boundary", "-declared-value-compute-node-boundary"),
    ]

    for key, arg in string_options:
        value = _pop_named(local, key, None)
        if value is not None:
            out.extend([arg, str(value)])
    for key, arg in size_options:
        value = _pop_named(local, key, None)
        if value is not None:
            if not isinstance(value, int) or value < 0:
                raise ValueError(f"activity-schedule {key} must be a non-negative integer")
            out.extend([arg, str(value)])
    for key, arg in bool_options:
        value = _pop_named(local, key, None)
        if value is not None:
            out.extend([arg, "true" if value else "false"])

    _ensure_no_extra_named("activity-schedule", local)
    return out


def _compile_emit_sv_kwargs(named: dict[str, Any]) -> None:
    local = dict(named)
    _ensure_no_extra_named("emit_sv", local)


def _compile_emit_verilator_repcut_package_kwargs(named: dict[str, Any]) -> None:
    local = dict(named)
    _ensure_no_extra_named("emit_verilator_repcut_package", local)


def _normalize_diagnostics_print_min_level(level: str) -> str:
    name = str(level).lower()
    if name == "warn":
        name = "warning"
    if name not in {"none", "warning", "error"}:
        raise ValueError("diagnostics print min level must be one of: none, warning, error")
    return name


def _normalize_diagnostics_raise_min_level(level: str) -> str:
    name = str(level).lower()
    if name == "warn":
        name = "warning"
    if name not in {"none", "warning", "error"}:
        raise ValueError("diagnostics raise min level must be one of: none, warning, error")
    return name


def _normalize_log_level(level: str) -> str:
    name = str(level).lower()
    if name == "warning":
        name = "warn"
    if name not in {"trace", "debug", "info", "warn", "error", "off"}:
        raise ValueError("log level must be one of: trace, debug, info, warn, error, off")
    return name


def _level_rank(level: str) -> int | None:
    if level is None:
        return None
    name = str(level).lower()
    if name in {"off", "none"}:
        return None
    if name == "warn":
        name = "warning"
    ranks = {
        "debug": 0,
        "info": 1,
        "warning": 2,
        "error": 3,
    }
    return ranks.get(name)


def _should_raise(diags: list[dict], threshold: str) -> bool:
    rank = _level_rank(threshold)
    if rank is None:
        return False
    for diag in diags or []:
        kind = str(diag.get("kind", "")).lower()
        if kind == "warn":
            kind = "warning"
        kind_rank = _level_rank(kind)
        if kind_rank is not None and kind_rank >= rank:
            return True
    return False


def _format_diagnostics(diags: list[dict]) -> str:
    return format_diagnostics(diags) or "wolvrix failed"


def format_diagnostics(diags: list[dict], *, min_level: str = "debug") -> str:
    threshold = _diagnostics_display_rank(min_level)
    if threshold is None:
        return ""
    parts: list[str] = []
    for diag in diags or []:
        kind = str(diag.get("kind", "")).lower()
        if kind == "warn":
            kind = "warning"
        rank = _level_rank(kind)
        if rank is None or rank < threshold:
            continue
        text = str(diag.get("text", "")).strip()
        if text:
            parts.append(text)
    return "\n".join(parts)


def print_diagnostics(diags: list[dict], *, min_level: str = "debug", file=None) -> None:
    text = format_diagnostics(diags, min_level=min_level)
    if not text:
        return
    stream = sys.stderr if file is None else file
    stream.write(text)
    if not text.endswith("\n"):
        stream.write("\n")
    if hasattr(stream, "flush"):
        stream.flush()


def _diagnostics_display_rank(level: str) -> int | None:
    name = str(level).lower()
    if name in {"off", "none"}:
        return None
    if name == "warn":
        name = "warning"
    if name not in {"debug", "info", "warning", "error"}:
        raise ValueError("diagnostics print level must be one of: debug, info, warning, error, none")
    return _level_rank(name)


def _raise_with_diagnostics(diags: list[dict]) -> None:
    exc = RuntimeError(_format_diagnostics(diags))
    setattr(exc, "diagnostics", list(diags))
    raise exc
