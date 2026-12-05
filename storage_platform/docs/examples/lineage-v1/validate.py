"""Check lineage documentation vectors only; no server, network or lineage CLI calls."""

import csv
import copy
import hashlib
import json
import math
from pathlib import Path
import re
import sys
from urllib.parse import unquote

from jsonschema import Draft202012Validator, FormatChecker, ValidationError


BASE = Path(__file__).resolve().parent
DOCS = BASE.parents[1]
sys.path.insert(0, str(DOCS.parent / "python"))
from sp_client.paths import check_manifest_path_set, resolve_target_path, validate_manifest_path


def require(condition, message):
    if not condition:
        raise ValueError(message)


def unique_object(pairs):
    result = {}
    for key, value in pairs:
        require(key not in result, f"duplicate JSON key: {key}")
        result[key] = value
    return result


def reject_constant(value):
    raise ValueError(f"non-finite JSON value: {value}")


def strict_values(value):
    if isinstance(value, dict):
        for key, child in value.items():
            strict_values(key)
            strict_values(child)
    elif isinstance(value, list):
        for child in value:
            strict_values(child)
    elif isinstance(value, str):
        value.encode("utf-8", errors="strict")
    elif isinstance(value, float):
        require(math.isfinite(value), "non-finite number")
    elif isinstance(value, int) and not isinstance(value, bool):
        require(abs(value) <= 2**53 - 1, "unsafe JSON integer")


def load(path):
    value = json.loads(path.read_text(encoding="utf-8"), object_pairs_hook=unique_object,
                       parse_constant=reject_constant)
    strict_values(value)
    return value


def canonical(value):
    # These vectors use ASCII keys and safe integers; this is not a full RFC 8785 encoder.
    def subset(item):
        if isinstance(item, dict):
            require(all(key.isascii() for key in item), "vector outside ASCII-key subset")
            for child in item.values():
                subset(child)
        elif isinstance(item, list):
            for child in item:
                subset(child)
        require(not isinstance(item, float), "vector outside integer subset")
    subset(value)
    return json.dumps(value, ensure_ascii=False, sort_keys=True, separators=(",", ":")).encode()


def sha(data):
    return hashlib.sha256(data).hexdigest()


def digest(value):
    return sha(canonical(value))


def identity(ref):
    return {key: value for key, value in ref.items()
            if key != "digest" or ref["kind"] in ("annotation", "qc", "checkpoint")}


def node_id(project, ref):
    return digest({"project_id": project, "identity": identity(ref)})[:32]


def normalize_native(value):
    """The ASCII-key subset of the native@1 normalization vector, before hashing."""
    result = copy.deepcopy(value)
    for link in result["links"]:
        link["input_roles"] = sorted(set(link["input_roles"]), key=lambda role: role.encode())
    links = {canonical(link): link for link in result["links"]}
    result["links"] = sorted(links.values(), key=lambda link: (
        link["type"].encode(), canonical(link["from"]), canonical(link["to"]),
        link["scope"].encode(), canonical(link["input_roles"])))
    gaps = {canonical(gap): gap for gap in result["gaps"]}
    result["gaps"] = sorted(gaps.values(), key=lambda gap: (
        gap["field"].encode(), gap["reason"].encode()))
    return result


def native_envelope(value):
    return {"record_type": value["record_type"], "record_id": value["native_id"],
            "producer": {"component": "platform/" + value["record_type"], "version": "native@1"},
            "occurred_at": None, "event_seq": None, "correction": None, "payload": value}


def local_refs(value, definitions):
    if isinstance(value, dict):
        if "$ref" in value:
            target = value["$ref"]
            require(target.startswith("#/$defs/") and target[8:] in definitions,
                    f"unresolved local schema reference: {target}")
        for child in value.values():
            local_refs(child, definitions)
    elif isinstance(value, list):
        for child in value:
            local_refs(child, definitions)


def source_object(directory, source):
    path = resolve_target_path(directory, source["path"])
    require(sha(path.read_bytes()) == source["sha256"], f"source digest: {path}")
    locator = source["locator"]
    if locator["kind"] == "jsonl_line":
        lines = path.read_text(encoding="utf-8").splitlines()
        line = locator["value"]
        require(1 <= line <= len(lines), "JSONL locator outside file")
        result = json.loads(lines[line - 1], object_pairs_hook=unique_object,
                            parse_constant=reject_constant)
    else:
        result = load(path)
        pointer = locator["value"]
        require(not pointer or pointer.startswith("/"), "invalid JSON Pointer")
        for token in pointer.split("/")[1:] if pointer else []:
            require(re.search(r"~(?![01])", token) is None, "bad JSON Pointer escape")
            token = token.replace("~1", "/").replace("~0", "~")
            if isinstance(result, list):
                require(re.fullmatch(r"0|[1-9][0-9]*", token) is not None,
                        "invalid JSON Pointer array index")
                result = result[int(token)]
            else:
                result = result[token]
    strict_values(result)
    require(isinstance(result, dict), "source locator must select an object")
    require(len(canonical(result)) <= 1024 * 1024, "payload byte limit")
    return result


def semantic(definition, value):
    if definition == "import_create":
        for key in ("index_path", "transfer_manifest_path"):
            validate_manifest_path(value[key])
    if definition == "import_task":
        require(value["processed"] <= value["total"], "processed exceeds total")
        for key in ("initial_counts", "current_counts"):
            require(sum(value[key].values()) == value["processed"], "item count mismatch")
        require(value["attempt"] <= value["max_attempts"], "attempt limit")
        require((value["completed_at"] is not None) ==
                (value["state"] in ("SUCCEEDED", "PARTIAL", "FAILED", "CANCELED")),
                "terminal task timestamp mismatch")
    if definition == "conflict_resolution":
        require((value["selected_record_sha256"] is not None) ==
                (value["decision"] == "SELECT_DECLARATION"), "selection digest mismatch")
    if definition == "data_usage":
        snapshot = load(BASE / "native/snapshot-projection.json")
        checkpoint = load(BASE / "basic-transfer/checkpoint.json")
        require(value["snapshot_id"] == snapshot["snapshot_id"], "wrong snapshot")
        if value["scope"] == "CHECKPOINT":
            require(all(value[key] == checkpoint[other] for key, other in (
                ("run_id", "run_id"), ("attempt_id", "attempt_id"),
                ("through_step", "step"), ("checkpoint_inventory_sha256", "inventory_sha256"))),
                "usage checkpoint boundary mismatch")
        members = {canonical(identity(ref)) for ref in snapshot["members"]}
        seen = set()
        for item in value["items"]:
            key = canonical(identity(item["episode_ref"]))
            require(key in members, "usage member/version absent from fixed snapshot")
            require((key, item["split"]) not in seen, "duplicate usage member/split")
            seen.add((key, item["split"]))
            # The native projection fixture assumes these 100 members are train members.
            # It does not validate a full real export's admission or split assignment.
            require(item["split"] == "train", "fixture member split mismatch")
            require(item["sampling_exposures"] > 0, "fixture lacks positive consumption")
            require(item.get("evaluation_ref") is None, "train item cannot bind an evaluation")
    if definition == "native_facts":
        for fact in value["facts"]:
            semantic("native_fact", fact)
    if definition == "native_fact":
        require((value["source_ref"] is None) != (value["native_ref"] is None),
                "native source must have exactly one reference")
        require(value == normalize_native(value), "native arrays are not canonical")
        if value["record_type"] == "platform_qc":
            payload = source_object(BASE / "native-adapters/sources/qc", value["source"])
            require(value["subject"]["digest"] == digest(payload), "QC digest is not the full episode object")
            require(value["subject"]["episode_index"] == payload["episode_index"], "QC episode mismatch")
            require(value["source"]["path"] == f"qc/episodes/{payload['episode_index']:06d}.json" and
                    value["source"]["locator"] == {"kind": "json_pointer", "value": ""},
                    "QC source must select its entire episode file")
    if definition == "query_report":
        require(value["counts"] == {key: len(value[key]) for key in ("nodes", "edges", "gaps", "impacts")},
                "report counts mismatch")
        require(value["truncated"] == bool(value["truncation_reasons"]), "truncation mismatch")
        coverage = value["coverage"]
        confirmed = coverage["confirmed_training_members"]
        if confirmed is not None:
            require(confirmed + coverage["unconfirmed_training_members"] ==
                    coverage["known_training_members"], "coverage counts mismatch")
    if definition == "query_export":
        semantic("query_report", value["report"])
        require(digest(value["report"]) == value["report_sha256"], "report hash mismatch")


def check_packages(validate, parsers):
    facts = {}
    file_count = 0
    packages = load(BASE / "package-cases.json")
    for case in packages:
        directory = BASE / case["directory"]
        manifest = load(directory / "manifest.json")
        index = load(directory / "lineage-index.json")
        require(manifest["transfer_id"] == index["transfer_id"] == case["transfer_id"],
                "transfer identity mismatch")
        listed = {entry["path"]: entry for entry in manifest["files"]}
        paths = [entry["path"] for entry in manifest["files"]]
        check_manifest_path_set(paths + ["manifest.json", "checksums.sha256"])
        actual = {str(path.relative_to(directory)) for path in directory.rglob("*") if path.is_file()}
        require(actual == set(paths) | {"manifest.json", "checksums.sha256"}, "unlisted package file")
        checksums = {}
        for line in (directory / "checksums.sha256").read_text().splitlines():
            checksum, name = line.split("  ", 1)
            require(name not in checksums, "duplicate checksum path")
            checksums[name] = checksum
        require(set(checksums) == set(paths) | {"manifest.json"}, "checksum coverage mismatch")
        for name, checksum in checksums.items():
            path = resolve_target_path(directory, name)
            data = path.read_bytes()
            require(sha(data) == checksum, f"checksum mismatch: {path}")
            if name in listed:
                require(listed[name]["sha256"] == checksum and listed[name]["size_bytes"] == len(data),
                        f"manifest file mismatch: {path}")
            file_count += 1
        require(sum(entry["size_bytes"] for entry in listed.values()) <= 256 * 1024 * 1024,
                "metadata batch limit")
        for record in index["records"]:
            source = record["source"]
            require(source["path"] in listed, "descriptor source not in manifest")
            require(not record["producer"]["component"].startswith("platform/"), "forged native producer")
            key = (record["record_type"], record["payload_schema_version"], "EXTERNAL")
            require(key in parsers, "external parser not registered")
            payload = source_object(directory, source)
            require(payload["schema_version"] == record["payload_schema_version"], "payload version mismatch")
            definition = parsers[key]["payload_definition"]
            validate(definition, payload)
            semantic(definition, payload)
            if record["record_type"] == "runtime_loaded":
                require(payload["event_type"] == "loaded", "runtime_loaded alias mismatch")
            refs = []
            if definition == "checkpoint":
                refs.append({"file": payload["inventory_file"], "sha256": payload["inventory_sha256"]})
            for field in ("model_inventory", "files_index", "report"):
                if field in payload:
                    refs.append(payload[field])
            if definition == "candidate" and payload["approval"]["evidence"]:
                refs.append(payload["approval"]["evidence"])
            for ref in refs:
                require(ref["file"] in listed and listed[ref["file"]]["sha256"] == ref["sha256"],
                        "dependent file missing or mismatched")
            fact = {key: record[key] for key in ("record_type", "record_id", "producer",
                                                "occurred_at", "event_seq", "correction")}
            fact["payload"] = payload
            require(record["record_id"] not in facts, "duplicate record vector")
            facts[record["record_id"]] = fact
    return packages, facts, file_count


def check_graph(validate, relations, facts):
    graph = load(BASE / "graph-vectors.json")
    project = graph["project_id"]
    known_facts = {}
    vectors = load(BASE / "fact-digests.json")
    for vector in vectors["records"]:
        fact = facts[vector["record_id"]]
        fact_sha = digest(fact)
        evidence = digest({"project_id": project, "producer": fact["producer"]["component"],
                           "record_id": fact["record_id"], "record_sha256": fact_sha})[:32]
        require(fact_sha == vector["record_sha256"] and evidence == vector["evidence_id"],
                "fact/evidence digest mismatch")
        known_facts[fact_sha] = evidence
    require(len(vectors["records"]) == len(facts), "missing fact vector")
    for native in load(BASE / "native-facts.json")["facts"]:
        source_object(BASE / "native", native["source"])
        fact = {"record_type": native["record_type"], "record_id": native["native_id"],
                "producer": {"component": "platform/" + native["record_type"], "version": "native@1"},
                "occurred_at": None, "event_seq": None, "correction": None, "payload": native}
        fact_sha = digest(fact)
        known_facts[fact_sha] = digest({"project_id": project, "producer": fact["producer"]["component"],
                                       "record_id": fact["record_id"], "record_sha256": fact_sha})[:32]
    nodes = {node["node_id"]: node for node in graph["nodes"]}
    edges = {edge["relation_id"]: edge for edge in graph["edges"]}
    require(len(nodes) == len(graph["nodes"]) and len(edges) == len(graph["edges"]), "duplicate graph ID")
    for node in nodes.values():
        validate("node", node)
        require(node_id(project, node["ref"]) == node["node_id"], "node ID mismatch")
    for edge in edges.values():
        validate("edge", edge)
        start, end = nodes[edge["from_node_id"]]["ref"], nodes[edge["to_node_id"]]["ref"]
        relation = relations[edge["type"]]
        require(start["kind"] in relation["from_kinds"] and end["kind"] in relation["to_kinds"],
                "illegal relation endpoints")
        expected = digest({"from": identity(start), "to": identity(end), "type": edge["type"],
                           "scope": edge["scope"], "record_sha256": edge["fact_sha256"]})[:32]
        require(expected == edge["relation_id"], "relation ID mismatch")
        require(edge["evidence_ids"] == [known_facts[edge["fact_sha256"]]], "unknown support evidence")
    require(sum(edge["type"] == "snapshot_contains" for edge in edges.values()) == 100, "snapshot size")
    require(sum(edge["type"] == "consumed_for_train" for edge in edges.values()) == 80, "consumption size")
    for filename in ("query-before-usage.json", "query-after-usage.json", "impact-member.json"):
        report = load(BASE / filename)
        page_nodes = {node["node_id"] for node in report["nodes"]}
        require(node_id(project, report["root"]) in page_nodes, "report lacks root")
        for node in report["nodes"]:
            require(node == nodes[node["node_id"]], "report node differs from graph")
        for edge in report["edges"]:
            require(edge == edges[edge["relation_id"]], "report edge differs from graph")
            require({edge["from_node_id"], edge["to_node_id"]} <= page_nodes, "missing endpoint")
            seq = report["as_of_registration_seq"]
            require(edge["valid_from_seq"] <= seq and
                    (edge["valid_to_seq"] is None or seq < edge["valid_to_seq"]), "future edge in report")
        # Check that the enumerated subgraph is reachable in this query's direction.
        # Terminal deployment targets may be shown, but may not expand to services.
        root = node_id(project, report["root"])
        reached, expanded, pending = {root}, set(), [root]
        while pending:
            current = pending.pop()
            if current in expanded:
                continue
            expanded.add(current)
            for edge in report["edges"]:
                rule = relations[edge["type"]]
                start, end = edge["from_node_id"], edge["to_node_id"]
                if rule[report["direction"].lower()] == "IN":
                    start, end = end, start
                if start == current:
                    reached.add(end)
                    if report["direction"] == "TRACE" or rule["impact_continues"]:
                        pending.append(end)
        require(reached == page_nodes, "unreachable node in report")
        for gap in report["gaps"]:
            require(gap["node_id"] is None or gap["node_id"] in page_nodes, "gap references missing node")
        for impact in report["impacts"]:
            current = node_id(project, report["root"])
            evidence = set()
            for relation_id in impact["path"]:
                edge = edges[relation_id]
                rule = relations[edge["type"]]
                start, end = (edge["from_node_id"], edge["to_node_id"])
                if rule["impact"] == "IN":
                    start, end = end, start
                require(current == start, "disconnected/directionally invalid impact path")
                require(rule["impact_continues"] or relation_id == impact["path"][-1], "terminal edge expanded")
                current = end
                evidence.update(edge["evidence_ids"])
            require(current == node_id(project, impact["entity"]), "impact endpoint mismatch")
            require(evidence == set(impact["evidence_ids"]), "impact support evidence mismatch")
        if report["direction"] == "IMPACT":
            check_fixture_impact_states(report, relations)
    return graph


def check_fixture_impact_states(report, relations):
    """Enumerate the tiny acyclic fixture's paths; not a production graph algorithm."""
    project = report["project_id"]
    root = node_id(project, report["root"])
    expected = {}

    def walk(current, path, visited, state):
        if current != root:
            key = (current, *state)
            if key not in expected or (len(path), path) < (len(expected[key]), expected[key]):
                expected[key] = path
        require(len(path) <= 16, "fixture exceeds its declared depth")
        for edge in report["edges"]:
            rule = relations[edge["type"]]
            start, end = edge["from_node_id"], edge["to_node_id"]
            if rule["impact"] == "IN":
                start, end = end, start
            if current != start or end in visited:
                continue
            classification, training, runtime, inherited, roles = state
            roles = tuple(sorted(set(roles) | set(edge["input_roles"])))
            kind = edge["type"]
            if kind == "snapshot_contains":
                classification = "SNAPSHOT_ONLY"
            elif kind == "declared_input_of_run":
                classification, training = "DECLARED_SOURCE", "DECLARED"
            elif kind == "consumed_for_train":
                classification, training = "CONFIRMED_TRAIN_USE", "CONFIRMED"
            elif kind == "declared_release_source":
                if training not in ("CONFIRMED", "RUN_USAGE_ONLY"):
                    classification, training = "DECLARED_SOURCE", "DECLARED"
            elif kind == "targeted_by_deployment":
                classification, runtime = "PLANNED_TARGET", "TARGET_ONLY"
            elif kind == "loaded_by_service":
                classification, runtime = "CONFIRMED_LOAD", "LOAD_REPORTED"
            elif kind == "used_by_episode":
                classification, runtime = "CONFIRMED_EPISODE_USE", "EPISODE_USE_REPORTED"
            else:
                require(kind in ("produced_checkpoint", "adapted_to_release"), "unsupported fixture path type")
            next_state = (classification, training, runtime, inherited, roles)
            next_path = path + (edge["relation_id"],)
            if rule["impact_continues"]:
                walk(end, next_path, visited | {end}, next_state)
            else:
                key = (end, *next_state)
                if key not in expected or (len(next_path), next_path) < (len(expected[key]), expected[key]):
                    expected[key] = next_path

    walk(root, (), {root}, ("SOURCE", "UNKNOWN", "NOT_APPLICABLE", False, ()))
    actual = {}
    for item in report["impacts"]:
        key = (node_id(project, item["entity"]), item["classification"], item["training_basis"],
               item["runtime_basis"], item["is_inherited"], tuple(sorted(item["input_roles"])))
        require(key not in actual, "duplicate impact state")
        actual[key] = tuple(item["path"])
    require(actual == expected, "missing impact state or incorrect shortest-path tie break")


def check_reports(graph):
    before = load(BASE / "query-before-usage.json")
    after = load(BASE / "query-after-usage.json")
    for filename in ("query-export.json", "query-page.json"):
        value = load(BASE / filename)
        require(value["report_sha256"] == digest(after), "fixed report hash mismatch")
    export = load(BASE / "query-export.json")
    require(export["report"] == after, "export changed report")
    page = load(BASE / "query-page.json")
    require(page["nodes"] == after["nodes"][:50] and all(not page[key] for key in ("edges", "gaps", "impacts")),
            "flattened first page mismatch")
    require(page["counts"] == after["counts"] and page["has_next_page"] and page["next_cursor"], "page metadata")
    scenarios = load(BASE / "expected-scenarios.json")["scenarios"]
    for case in scenarios:
        if "snapshot_members" in case:
            report = load(BASE / case["report"])
            coverage = report["coverage"]
            require(sum(edge["type"] == "snapshot_contains" for edge in report["edges"]) == case["snapshot_members"],
                    "snapshot scenario mismatch")
            require(coverage["confirmed_training_members"] == case["confirmed_training_members"] and
                    coverage["usage"] == case["usage"], "usage scenario mismatch")
        if "expected_report_sha256" in case:
            require(digest(before) == case["expected_report_sha256"], "old report changed")
        if "required_relation_types" in case:
            require(set(case["required_relation_types"]) <= {edge["type"] for edge in graph["edges"]}, "robot binding missing")
            require(case["current_robot_state"] == "UNKNOWN", "offline state mistaken for current state")
    require(not any(edge["type"] == "consumed_for_train" for edge in before["edges"]), "future usage leaked")
    require(sum(edge["type"] == "consumed_for_train" for edge in after["edges"]) == 80, "after usage mismatch")
    require(not list(BASE.glob("*-transfer/**/*.bin")), "weight payload accidentally included")


def check_decisions(validate, relations):
    vectors = load(BASE / "native-adapter-cases.json")
    project = vectors["project_id"]
    expected_types = {item["record_type"] for item in load(BASE / "parser-registry.json")["items"]
                      if item["origin"] == "NATIVE"}
    require({case["record_type"] for case in vectors["cases"]} == expected_types and
            len(vectors["cases"]) == 6, "native adapter coverage mismatch")
    sources = {}
    for case in vectors["cases"]:
        value = load(BASE / case["file"])
        validate("native_fact", value)
        semantic("native_fact", value)
        require(value["record_type"] == case["record_type"], "adapter record type mismatch")
        payload = source_object(BASE / case["source_directory"], value["source"])
        sources[value["record_type"]] = (value, payload, BASE / case["source_directory"])
        fact_sha = digest(native_envelope(value))
        require(fact_sha == case["expected_record_sha256"], "native fact digest mismatch")
        evidence = digest({"project_id": project, "producer": "platform/" + value["record_type"],
                           "record_id": value["native_id"], "record_sha256": fact_sha})[:32]
        require(evidence == case["expected_evidence_id"] and
                node_id(project, value["subject"]) == case["expected_subject_node_id"], "native identity mismatch")
        if value["native_ref"]:
            require(value["native_ref"]["sha256"] == value["source"]["sha256"], "native source digest mismatch")
            if value["native_ref"]["kind"] in ("PACKAGE_MANIFEST", "WORKFLOW_HISTORY"):
                require((BASE / case["source_directory"] / value["source"]["path"]).read_bytes() ==
                        canonical(payload) + b"\n", "internal export byte representation mismatch")
        for link in value["links"]:
            validate("relation_assertion", link)
            rule = relations[link["type"]]
            require(link["scope"] in rule["allowed_scopes"] and
                    set(link["input_roles"]) <= set(rule["allowed_input_roles"]) and
                    len(link["input_roles"]) >= rule["min_input_roles"], "native relation constraint mismatch")
    context = load(BASE / vectors["context_file"])
    package, manifest, _ = sources["platform_package"]
    mapping = context["ingest_mapping"][0]
    require(mapping["package_ref"] == package["subject"] and
            package["links"][0]["from"]["id"] == mapping["episode_id"] and
            any(entry["path"] == mapping["path"] and entry["sha256"] == mapping["file_sha256"]
                for entry in manifest["entries"]), "package link lacks explicit ingest mapping")
    conversion, report, _ = sources["platform_conversion"]
    require(context["conversion"]["state"] == "SUCCEEDED" and
            conversion["subject"] == context["conversion"]["result_ref"] and
            report["source"] == {"package_id": package["subject"]["id"], "version": package["subject"]["version"]},
            "conversion source/result mismatch")
    member_link = next(link for link in conversion["links"] if link["type"] == "derived_from")
    require(report["provenance"]["episode_map"][0]["path"] == mapping["path"] and
            member_link["from"]["episode_index"] == report["provenance"]["episode_map"][0]["episode_index"] and
            member_link["to"]["id"] == mapping["episode_id"], "conversion episode mapping mismatch")
    annotation, row, _ = sources["platform_annotation"]
    require(annotation["subject"]["digest"] == annotation["source"]["sha256"] and
            annotation["subject"]["episode_index"] == row["episode_index"], "annotation file/row identity mismatch")
    require(context["annotation_submission"]["annotation_digest"] == annotation["subject"]["digest"],
            "formal submission identity mismatch")
    qc, report, qc_dir = sources["platform_qc"]
    index = load(qc_dir / "qc/index.json")
    require(qc["subject"]["digest"] not in (digest(index["episodes"][0]), digest({"decision": report["decision"]})),
            "QC identity must not hash index row or decision")
    reformatted = json.dumps(report, ensure_ascii=False, sort_keys=True, indent=4).encode()
    require(sha(reformatted) != qc["source"]["sha256"] and digest(json.loads(reformatted)) == qc["subject"]["digest"],
            "QC whitespace change altered semantic identity")
    require(qc["links"][0]["from"] == annotation["subject"] and
            report["annotation_digest"] == annotation["subject"]["digest"], "QC annotation binding mismatch")
    review, body, _ = sources["platform_review"]
    require(review["subject"]["id"] == body["review_id"] == review["native_ref"]["review_id"] and
            review["native_ref"]["review_seq"] == body["review_seq"] and
            body["qc_ref"]["report_sha256"] == qc["source"]["sha256"] and
            review["links"][0]["from"] == qc["subject"], "review fixed reference mismatch")
    require(body["qc_ref"] == context["qc_ref"], "review context source mismatch")
    snapshot, body, directory = sources["platform_snapshot"]
    require(body["snapshot_id"] == snapshot["subject"]["id"], "snapshot identity mismatch")
    for entry in body["episodes"]:
        source_object(directory, {"path": entry["evidence_file"], "sha256": entry["evidence_sha256"],
                                  "locator": {"kind": "json_pointer", "value": ""}})
    source_object(directory, {"path": body["splits_file"], "sha256": body["splits_sha256"],
                              "locator": {"kind": "json_pointer", "value": ""}})
    permutations = load(BASE / "native-normalization-cases.json")
    for case in permutations["cases"]:
        raw, expected = load(BASE / case["input"]), load(BASE / case["canonical"])
        require(raw != expected and digest(native_envelope(raw)) != case["expected_record_sha256"],
                "permutation vector does not expose order dependence")
        normalized = normalize_native(raw)
        require(normalized == expected and digest(native_envelope(normalized)) == case["expected_record_sha256"],
                "real-time/backfill canonical digest differs")
        require(normalize_native(normalized) == normalized, "normalization is not idempotent")
    # Keep sharding after sorting/deduplication; reverse enumeration must preserve part IDs and hashes.
    template = copy.deepcopy(sources["platform_conversion"][0])
    original = template["links"][0]
    template["links"] = []
    for number in range(101):
        link = copy.deepcopy(original)
        link["to"]["id"] = f"{number + 1:032x}"
        template["links"].append(link)
    def shard(value):
        value = normalize_native(value)
        result = []
        for offset in range(0, len(value["links"]), 100):
            part = copy.deepcopy(value)
            part["links"] = value["links"][offset:offset + 100]
            part["native_id"] += f"/part/{offset // 100 + 1:06d}"
            result.append(part)
        return result
    reversed_input = copy.deepcopy(template)
    reversed_input["links"].reverse()
    parts = shard(template)
    require(parts == shard(reversed_input), "shard content depends on enumeration order")
    boundary = permutations["shard_boundary"]
    require(len(template["links"]) == boundary["link_count"] and
            [len(part["links"]) for part in parts] == boundary["part_sizes"] and
            [part["native_id"].removeprefix(template["native_id"]) for part in parts] == boundary["part_suffixes"],
            "native shard boundary mismatch")
    for part in parts:
        validate("native_fact", part)
    lifecycle = load(BASE / "lifecycle-cases.json")["cases"]
    for case in lifecycle:
        receipt = load(BASE / case["file"])
        validate("native_lifecycle_receipt", receipt)
        require(digest(receipt) == case["receipt_sha256"], "lifecycle receipt digest mismatch")
        require(case["before_registration_seq"] == case["after_registration_seq"] and
                all(case[key] == 0 for key in ("nodes_changed", "edges_added", "edges_closed")) and
                case["report_sha256_before"] == case["report_sha256_after"] ==
                digest(load(BASE / "query-after-usage.json")), "lifecycle unexpectedly changes graph/report")
        require(case["availability"] == ("available" if receipt["event_kind"] == "SNAPSHOT_DISABLED" else "deleted"),
                "disabled and deleted source availability confused")
        expected_source = package["source"]["sha256"] if receipt["event_kind"] == "VERSION_DELETED" else snapshot["source"]["sha256"]
        require(receipt["source_sha256"] == expected_source, "lifecycle source byte digest mismatch")
    error = load(BASE / "watermark-out-of-range.json")
    require(error["error"]["code"] == "lineage_watermark_out_of_range" and
            error["details"]["requested_registration_seq"] > error["details"]["current_registration_seq"],
            "watermark error vector mismatch")
    for case in load(BASE / "export-response-cases.json")["cases"]:
        ext, headers = case["format"], case["headers"]
        require(headers["Content-Type"] == {"json": "application/json; charset=utf-8", "csv": "text/csv; charset=utf-8"}[ext],
                "export media type mismatch")
        require(headers["Content-Disposition"] ==
                f'attachment; filename="lineage-{case["query_id"]}-{case["as_of_registration_seq"]}.{ext}"' and
                headers["Cache-Control"] == "private, no-store" and
                headers["X-Content-Type-Options"] == "nosniff" and not case["bom"], "export headers mismatch")
    states = load(BASE / "node-state-cases.json")["cases"]
    for case in states:
        expected = "CONFLICT" if case["entity_conflict"] else "KNOWN" if case["has_definition"] else "PENDING_REFERENCE"
        require(case["expected_state"] == expected and not case["disputed_relation_in_edges"],
                "node/edge conflict policy mismatch")
    return len(vectors["cases"]), len(permutations["cases"]), len(lifecycle), len(states)


def check_csv():
    columns = ("row_type query_id as_of_registration_seq observed_at entity_json classification training_basis "
               "runtime_basis is_inherited path_json evidence_ids_json gap_codes_json truncated truncation_reasons_json").split()
    for name, report_name in (("impact-member.csv", "impact-member.json"), ("empty-impact.csv", "query-before-usage.json")):
        report = load(BASE / report_name)
        with (BASE / name).open(newline="", encoding="utf-8") as stream:
            reader = csv.DictReader(stream)
            require(reader.fieldnames == columns, "CSV column order")
            rows = list(reader)
        require(len(rows) == max(1, len(report["impacts"])), "CSV row count")
        for row, item in zip(rows, report["impacts"] or [None]):
            require(row["query_id"] == report["query_id"] and
                    int(row["as_of_registration_seq"]) == report["as_of_registration_seq"] and
                    row["observed_at"] == report["observed_at"], "CSV report identity")
            require(row["truncated"] == str(report["truncated"]).lower() and
                    json.loads(row["truncation_reasons_json"]) == report["truncation_reasons"], "CSV truncation")
            require(all(not value or value[0] not in "=+-@\t\r\n" for value in row.values()), "unsafe CSV cell")
            if item is None:
                require(row["row_type"] == "REPORT" and row["entity_json"] == "null" and not row["classification"],
                        "empty CSV lacks REPORT row")
                require(json.loads(row["gap_codes_json"]) == [gap["code"] for gap in report["gaps"]], "empty CSV gap loss")
            else:
                require(row["row_type"] == "IMPACT", "wrong CSV row type")
                for key in ("entity", "path", "evidence_ids", "gap_codes"):
                    require(json.loads(row[key + "_json"]) == item[key], "CSV structured field mismatch")
                for key in ("classification", "training_basis", "runtime_basis"):
                    require(row[key] == item[key], "CSV basis mismatch")
                require(row["is_inherited"] == str(item["is_inherited"]).lower(), "CSV inheritance")


def check_links():
    files = [BASE / "README.md"] + [DOCS / name for name in (
        "data-lineage-design.md", "data-loop-common-contract.md", "data-loop-joint-acceptance.md",
        "api.md", "training-pipeline-design.md", "model-deployment-design.md")]
    count = 0
    for path in files:
        for raw in re.findall(r"\]\(([^)]+)\)", path.read_text(encoding="utf-8")):
            target = unquote(raw.strip("<> ").split("#", 1)[0])
            if not target or re.match(r"^[a-z]+:", target):
                continue
            require((path.parent / target).is_file(), f"broken local link in {path.name}: {target}")
            count += 1
    return count


def main():
    registry = load(DOCS / "contracts/lineage-v1.schema.json")
    Draft202012Validator.check_schema(registry)
    definitions = registry["$defs"]
    local_refs(definitions, definitions)

    def validate(name, value):
        schema = {"$schema": registry["$schema"], "$defs": definitions, "$ref": "#/$defs/" + name}
        Draft202012Validator(schema, format_checker=FormatChecker()).validate(value)

    parsers = load(BASE / "parser-registry.json")["items"]
    parser_map = {(item["record_type"], item["payload_schema_version"], item["origin"]): item for item in parsers}
    require(len(parsers) == len(parser_map) == 18, "parser registry mismatch")
    for item in parsers:
        require(item["payload_definition"] in definitions, "unknown payload definition")
        require(item["record_type"].startswith("platform_") == (item["origin"] == "NATIVE"), "native origin mismatch")
    relations = load(BASE / "relation-registry.json")["items"]
    relation_map = {item["type"]: item for item in relations}
    require(len(relations) == len(relation_map) == 28, "relation registry mismatch")
    require(set(relation_map) == set(definitions["relation_type"]["enum"]), "relation enum mismatch")
    kinds = set(definitions["named_ref"]["properties"]["kind"]["enum"]) | {
        "package", "derived_episode", "annotation", "qc", "checkpoint"}
    for item in relations:
        require(set(item["from_kinds"] + item["to_kinds"]) <= kinds, "unknown relation entity kind")
        require(item["min_input_roles"] <= len(item["allowed_input_roles"]), "unsatisfiable role constraint")
        for name in ("relation_assertion", "edge"):
            rule = next(rule["then"]["properties"] for rule in definitions[name]["allOf"]
                        if rule["if"]["properties"]["type"]["const"] == item["type"])
            require(rule["scope"]["enum"] == item["allowed_scopes"] and
                    rule["input_roles"].get("items", {}).get("enum", []) == item["allowed_input_roles"] and
                    rule["input_roles"]["minItems"] == item["min_input_roles"] and
                    rule["input_roles"]["maxItems"] == len(item["allowed_input_roles"]),
                    f"registry/schema constraints differ: {item['type']}")
    cases = load(BASE / "cases.json")
    for case in cases:
        valid = True
        try:
            value = load(BASE / case["file"])
            validate(case["definition"], value)
            semantic(case["definition"], value)
        except (ValueError, ValidationError):
            valid = False
        require(valid == case["valid"], f"unexpected vector outcome: {case['file']}")
    packages, facts, file_count = check_packages(validate, parser_map)
    graph = check_graph(validate, relation_map, facts)
    check_reports(graph)
    check_csv()
    adapters, permutations, lifecycle, states = check_decisions(validate, relation_map)
    links = check_links()
    print(f"PASS: {len(definitions)} definitions, {len(cases)} cases "
          f"({sum(not case['valid'] for case in cases)} expected rejections), "
          f"{len(parsers)} parsers, {len(relations)} relations, {len(packages)} offline packages, "
          f"{file_count} file hashes, {len(graph['nodes'])} nodes/{len(graph['edges'])} edges, "
          f"2 CSV exports, {links} local links")
    print(f"PASS: {adapters} native adapters, {permutations} order-invariance vectors, "
          f"101-link sharding, {lifecycle} audit-only lifecycle receipts, {states} node states, export headers")
    print("Documentation vectors only; backend/CLI/Web/distributed/real offline acceptance NOT_EXECUTED.")


if __name__ == "__main__":
    main()
