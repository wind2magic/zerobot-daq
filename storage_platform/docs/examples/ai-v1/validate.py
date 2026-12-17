"""Validate documentation contracts and synthetic fixtures; no model calls."""

import base64
import hashlib
import json
import math
from pathlib import Path
import re
from urllib.parse import unquote

from jsonschema import Draft202012Validator, FormatChecker, ValidationError


BASE = Path(__file__).resolve().parent
DOCS = BASE.parents[1]


def unique_object(pairs):
    result = {}
    for key, value in pairs:
        if key in result:
            raise ValueError(f"duplicate key: {key}")
        result[key] = value
    return result


def reject_constant(value):
    raise ValueError(f"non-finite JSON value: {value}")


def load(path):
    return json.loads(path.read_text(), object_pairs_hook=unique_object,
                      parse_constant=reject_constant)


def require(condition, message):
    if not condition:
        raise ValueError(message)


def finite_numbers(value):
    if isinstance(value, dict):
        for item in value.values():
            finite_numbers(item)
    elif isinstance(value, list):
        for item in value:
            finite_numbers(item)
    elif isinstance(value, float):
        require(math.isfinite(value), "non-finite number")
    elif isinstance(value, int) and not isinstance(value, bool):
        require(abs(value) <= 2**53 - 1, "unsafe JSON integer")


def semantic(definition, value):
    finite_numbers(value)
    if definition.startswith("profile_") and definition in ("profile_write", "profile_update"):
        require("latest" not in value["model"].lower(), "mutable model alias")
        require({"TEXT", "IMAGE"}.issubset(value["modalities"]), "missing input modality")
        require(value["materialization"]["overlap_us"] < value["materialization"]["window_us"],
                "overlap must be shorter than window")
        require((value["chat_token_field"] is None) == (value["protocol"] == "responses"),
                "token field does not match protocol")
        require(value["enabled"] or bool(value["disabled_reason"]), "missing disabled reason")
    if definition in ("endpoint_write", "endpoint_update"):
        require((not value["allowed_cidrs"]) == (value["network_class"] == "PUBLIC"),
                "endpoint CIDR policy mismatch")
    if definition in ("prompt_write", "prompt_update"):
        require(value["user_text"].count("{{context_json}}") == 1, "context placeholder count")
        rest = value["user_text"].replace("{{context_json}}", "") + value["system_text"]
        require("{{" not in rest and "}}" not in rest, "unsupported template expansion")
    if definition == "task_create":
        seen = set()
        for selection in value["episode_selection"]:
            require(selection["episode_id"] not in seen, "duplicate Episode")
            seen.add(selection["episode_id"])
            require(selection["start_us"] < selection["end_us"], "empty selection")
            target = selection["target"]
            if value["task_kind"] == "ANNOTATION_CANDIDATE":
                require("base_submission_id" in target, "wrong annotation target")
                require((target["base_submission_id"] is None) ==
                        (target["base_annotation_digest"] is None), "partial baseline")
            else:
                require("qc_ref" in target, "missing QC target")
                require(target["qc_ref"]["annotation_digest"] == target["annotation_digest"],
                        "QC digest mismatch")
    if definition in ("model_annotation", "model_qc"):
        for item in value["items"]:
            start, end = item["start_us"], item["end_us"]
            require((start is None) == (end is None), "partial time range")
            if start is not None:
                require(0 <= start <= end <= 10_000_000, "fixture window bounds")
                if definition == "model_annotation":
                    require((start == end) == (item["kind"] == "point"), "event kind/time mismatch")
            require(set(item["evidence_ids"]) <= {"8" * 32}, "unknown fixture evidence")
            if definition == "model_annotation":
                # label_id 现在是可选的（clip 标签就是自由文本 note）；出现时必须是本合成上下文的标签。
                require(item.get("label_id", "9" * 32) == "9" * 32, "unknown fixture label")
                require(isinstance(item.get("note"), str) and item["note"].strip() != "",
                        "annotation item must carry a non-empty note")
    if definition == "window_result":
        if value["outcome"] == "SUCCEEDED":
            require(all(value[key] is not None for key in
                        ("call_id", "materialization_blob_id", "output_blob_id", "response_metadata")),
                    "success without output evidence")
            require(value["error_code"] is None, "success with error")
        else:
            require(bool(value["error_code"]), "failure without error code")
    if definition == "draft_import":
        for choice in value["suggestions"]:
            if choice["action"] == "ACCEPT":
                require(choice["adjusted_event"] is None, "ACCEPT cannot replace content")
            else:
                require(choice["adjusted_event"] is not None and bool(choice["reason"]),
                        "ADJUST needs event and reason")
    if definition == "task_response":
        semantic("task", value["task"])
    if definition == "task":
        counts = value["window_counts"]
        require(counts["total"] == sum(count for key, count in counts.items() if key != "total"),
                "window count mismatch")
        require(value["attempt"] <= value["max_attempts"], "attempt limit exceeded")
        require(value["calls_used"] <= value["max_http_calls"], "call budget exceeded")
    if definition == "materialization":
        window = value["window"]
        require(window["start_us"] < window["end_us"], "empty materialization window")
        evidence_ids = [item["evidence_id"] for item in value["files"]]
        require(len(evidence_ids) == len(set(evidence_ids)), "duplicate materialized evidence")
        frames = 0
        rows = 0
        for item in value["files"]:
            locator = item["locator"]
            kind = locator["kind"]
            require((item["modality"] == "IMAGE") == (kind == "frame"), "image locator mismatch")
            require((item["modality"] in ("STATE", "ACTION")) == (kind == "signal"),
                    "signal locator mismatch")
            if kind == "frame":
                frames += 1
                require(window["start_us"] <= locator["source_time_us"] < window["end_us"],
                        "frame outside window")
            elif kind == "signal":
                rows += 1
                require(locator["offset_us"] == locator["source_time_us"] - locator["grid_time_us"],
                        "incorrect signed offset")
        require(value["frame_count"] == frames and value["state_row_count"] == rows,
                "materialization count mismatch")
    if definition == "profile_check_complete":
        if value["state"] == "SUCCEEDED":
            require(value["error_code"] is None and value["response_model"] is not None and
                    value["latency_ms"] is not None, "invalid successful check")
        else:
            require(bool(value["error_code"]), "failed check without error")


def strict_schema(value):
    if isinstance(value, dict):
        if value.get("type") == "object":
            require(value.get("additionalProperties") is False, "non-strict output object")
            require(set(value.get("required", [])) == set(value.get("properties", {})),
                    "strict output must require every property")
        require("$ref" not in value, "wire schema must expand references")
        for child in value.values():
            strict_schema(child)
    elif isinstance(value, list):
        for child in value:
            strict_schema(child)


def local_references(value, definitions):
    if isinstance(value, dict):
        if "$ref" in value:
            target = value["$ref"]
            require(target.startswith("#/$defs/") and target[len("#/$defs/"):] in definitions,
                    f"unresolved contract reference: {target}")
        for child in value.values():
            local_references(child, definitions)
    elif isinstance(value, list):
        for child in value:
            local_references(child, definitions)


def main():
    registry = load(DOCS / "contracts" / "ai-v1.schema.json")
    Draft202012Validator.check_schema(registry)
    definitions = registry["$defs"]
    local_references(definitions, definitions)
    cases = load(BASE / "cases.json")
    for case in cases:
        schema = {"$schema": registry["$schema"], "$defs": definitions,
                  "$ref": "#/$defs/" + case["definition"]}
        validator = Draft202012Validator(schema, format_checker=FormatChecker())
        value = load(BASE / case["file"])
        valid = True
        try:
            validator.validate(value)
            semantic(case["definition"], value)
        except (ValueError, ValidationError):
            valid = False
        require(valid == case["valid"], f"unexpected fixture outcome: {case['file']}")

    # These fixtures use only the ASCII-key/integer subset of JCS.
    manifest_bytes = (BASE / "input-manifest.json").read_bytes()
    manifest = load(BASE / "input-manifest.json")
    require(manifest_bytes == json.dumps(manifest, sort_keys=True, ensure_ascii=False,
                                        separators=(",", ":")).encode(), "manifest byte encoding differs")
    task = load(BASE / "task-queued.json")["task"]
    manifest_digest = hashlib.sha256(manifest_bytes).hexdigest()
    require(task["input_manifest_digest"] == task["input_manifest_ref"]["sha256"] == manifest_digest,
            "input manifest digest mismatch")
    require(task["input_manifest_ref"]["size_bytes"] == len(manifest_bytes), "manifest size mismatch")
    for window in manifest["windows"]:
        identity = {key: window[key] for key in ("episode_id", "start_us", "end_us")}
        identity["task_id"] = manifest["task_id"]
        encoded = json.dumps(identity, sort_keys=True, separators=(",", ":")).encode()
        require(window["window_id"] == hashlib.sha256(encoded).hexdigest()[:32], "window ID mismatch")
    materialization = load(BASE / "materialization.json")
    require(materialization["input_manifest_digest"] == manifest_digest, "materialization input mismatch")
    jpeg = (BASE / "synthetic-frame.jpg").read_bytes()
    materialized_file = materialization["files"][0]
    require(materialized_file["sha256"] == hashlib.sha256(jpeg).hexdigest() and
            materialized_file["size_bytes"] == len(jpeg), "materialized JPEG metadata mismatch")

    wires = load(BASE / "wire-cases.json")
    for case in wires:
        request = load(BASE / case["request"])
        response = load(BASE / case["response"])
        require(request["stream"] is False and request["store"] is False, "stateful/streaming request")
        if case["protocol"] == "responses":
            require(response["status"] == "completed", "incomplete Responses fixture")
            content = request["input"][0]["content"]
            image_url = content[1]["image_url"]
            mode = request.get("text", {}).get("format", {}).get("type", "prompt_json")
            format_value = request.get("text", {}).get("format")
            output = response["output"][0]["content"][0]["text"]
            require("messages" not in request and "max_output_tokens" in request, "wrong Responses shape")
        else:
            require(response["choices"][0]["finish_reason"] == "stop", "incomplete Chat fixture")
            content = request["messages"][1]["content"]
            image_url = content[1]["image_url"]["url"]
            mode = request.get("response_format", {}).get("type", "prompt_json")
            format_value = request.get("response_format")
            if mode == "json_schema":
                format_value = format_value["json_schema"]
            output = response["choices"][0]["message"]["content"]
            require("input" not in request and "max_completion_tokens" in request, "wrong Chat shape")
        require(mode == case["mode"], "output mode mismatch")
        require(image_url.startswith("data:image/jpeg;base64,"), "unexpected image encoding")
        require(base64.b64decode(image_url.split(",", 1)[1], validate=True) ==
                (BASE / "synthetic-frame.jpg").read_bytes(), "JPEG mismatch")
        value = json.loads(output, object_pairs_hook=unique_object, parse_constant=reject_constant)
        require(value == load(BASE / case["expected"]), "normalized outputs differ")
        semantic(case["definition"], value)
        if mode == "json_schema":
            require(format_value["strict"] is True, "strict mode missing")
            strict_schema(format_value["schema"])
            Draft202012Validator(format_value["schema"]).validate(value)

    documents = [DOCS / name for name in ("ai-annotation-qc-design.md", "api.md",
                  "data-loop-common-contract.md", "data-loop-joint-acceptance.md",
                  "lerobot-annotation-design.md", "annotation-quality-delivery-workflow.md")]
    documents.append(BASE / "README.md")
    links = 0
    for document in documents:
        for target in re.findall(r"\]\(([^)\s]+)\)", document.read_text()):
            if target.startswith(("https://", "http://", "#", "mailto:")):
                continue
            path = unquote(target.split("#", 1)[0].split(":", 1)[0])
            require((document.parent / path).exists(), f"broken link: {document.name}: {target}")
            links += 1
    print(f"PASS: {len(definitions)} definitions, {len(cases)} cases, {len(wires)} wire pairs, {links} local links")


if __name__ == "__main__":
    main()
