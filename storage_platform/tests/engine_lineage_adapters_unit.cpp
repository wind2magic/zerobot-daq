/**
 * @file engine_lineage_adapters_unit.cpp
 * @brief 平台内部六个 native@1 适配器的确定性单测。
 *
 * 约束：
 *   - 规范向量内嵌为常量，运行期不读取 docs/ 或任何文件。
 *   - 断言只依赖输入字节与 native@1 的规范化/校验实现，不使用时钟或网络。
 */

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

#include "common/crypto.h"
#include "engine/lineage.h"
#include "engine/lineage_adapters.h"

namespace {

using sp::Json;
using namespace sp::engine::lineage;

int g_nChecks = 0;
int g_nFailures = 0;

void check(bool bOk, const std::string &strWhat) {
    ++g_nChecks;
    if (!bOk) {
        ++g_nFailures;
        std::cerr << "FAIL: " << strWhat << "\n";
    }
}

Json parse(const char *szText) { return sp::parseJsonStrict(szText, "内嵌适配器向量"); }

const char *const kSourceContext = R"json(
{
  "schema_version": 1,
  "origin": "SYNTHETIC_TRUSTED_PLATFORM_CONTEXT",
  "ingest_mapping": [
    {
      "package_ref": {
        "kind": "package",
        "id": "dddddddddddddddddddddddddddddddd",
        "version": 1,
        "digest": "4444444444444444444444444444444444444444444444444444444444444444"
      },
      "path": "raw/episode.hdf5",
      "file_sha256": "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
      "episode_id": "robot-native/batch-001/attempt-001"
    }
  ],
  "conversion": {
    "state": "SUCCEEDED",
    "source_ref": {
      "kind": "package",
      "id": "dddddddddddddddddddddddddddddddd",
      "version": 1,
      "digest": "4444444444444444444444444444444444444444444444444444444444444444"
    },
    "result_ref": {
      "kind": "package",
      "id": "eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee",
      "version": 6,
      "digest": "5555555555555555555555555555555555555555555555555555555555555555"
    }
  },
  "annotation_submission": {
    "package_id": "eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee",
    "version": 6,
    "episode_index": 0,
    "annotation_digest": "65e41828c165bb04330dae0f5dda2dbb8fd552c93fff635d857047525205ba5b"
  },
  "qc_ref": {
    "package_id": "ffffffffffffffffffffffffffffffff",
    "version": 1,
    "source_package_id": "eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee",
    "source_version": 6,
    "episode_index": 0,
    "annotation_digest": "65e41828c165bb04330dae0f5dda2dbb8fd552c93fff635d857047525205ba5b",
    "report_blob_id": "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb",
    "report_sha256": "fd8fe52061b972a06b4ddf5f290dbb870c656b303340963551be6f276e8830cc",
    "versions": {
      "qc_rule_version": "synthetic-1"
    }
  }
}
)json";

const char *const kManifest = R"json(
{
  "entries": [
    {
      "blob_id": "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
      "path": "raw/episode.hdf5",
      "role": "raw",
      "sha256": "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
      "size_bytes": 4096
    }
  ],
  "metadata": {
    "device": "robot-native",
    "tags": {},
    "task": "synthetic demonstration"
  }
}
)json";

const char *const kConversionReport = R"json(
{
  "schema_version": 1,
  "source": {
    "package_id": "dddddddddddddddddddddddddddddddd",
    "version": 1
  },
  "provenance": {
    "hdf5_digest": "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
    "lerobot_digest": "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb",
    "episode_map": [
      {
        "path": "raw/episode.hdf5",
        "episode_index": 0
      }
    ]
  }
}
)json";

const char *const kAnnotationEntry = R"json(
{
  "episode_id": "robot-native/batch-001/attempt-001",
  "episode_index": 0,
  "events": [],
  "schema_version": 1
}
)json";

const char *const kQcIndex = R"json(
{
  "schema_version": 1,
  "source": {
    "package_id": "eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee",
    "version": 6,
    "manifest_digest": "5555555555555555555555555555555555555555555555555555555555555555"
  },
  "episodes": [
    {
      "episode_index": 0,
      "decision": "REVIEW",
      "score": 75,
      "annotation_digest": "65e41828c165bb04330dae0f5dda2dbb8fd552c93fff635d857047525205ba5b"
    }
  ],
  "result_ref": {
    "package_id": "ffffffffffffffffffffffffffffffff",
    "version": 1,
    "manifest_digest": "6666666666666666666666666666666666666666666666666666666666666666"
  }
}
)json";

const char *const kQcEpisode = R"json(
{
  "schema_version": 1,
  "episode_index": 0,
  "annotation_digest": "65e41828c165bb04330dae0f5dda2dbb8fd552c93fff635d857047525205ba5b",
  "decision": "REVIEW",
  "priority": "P1",
  "scores": {
    "events": 75
  },
  "events": [],
  "issues": [
    {
      "code": "SYNTHETIC_REVIEW",
      "reason": "synthetic issue; no real QC performed"
    }
  ]
}
)json";

const char *const kReviewBody = R"json(
{
  "created_at": "2026-11-11T00:00:00Z",
  "decision": "ACCEPT",
  "episode_index": 0,
  "issue_resolutions": [
    {
      "issue_id": "addbaaec833aeaa89b742c97",
      "reason": "synthetic review resolution",
      "status": "verified"
    }
  ],
  "package_id": "eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee",
  "qc_ref": {
    "annotation_digest": "65e41828c165bb04330dae0f5dda2dbb8fd552c93fff635d857047525205ba5b",
    "episode_index": 0,
    "package_id": "ffffffffffffffffffffffffffffffff",
    "report_blob_id": "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb",
    "report_sha256": "fd8fe52061b972a06b4ddf5f290dbb870c656b303340963551be6f276e8830cc",
    "source_package_id": "eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee",
    "source_version": 6,
    "version": 1,
    "versions": {
      "qc_rule_version": "synthetic-1"
    }
  },
  "review_id": "77777777777777777777777777777777",
  "review_seq": 1,
  "reviewer_id": "synthetic-reviewer",
  "schema_version": 2
}
)json";

const char *const kSnapshot = R"json(
{
  "schema_version": 1,
  "snapshot_id": "snapshot-native-adapters-001",
  "synthetic_projection": true,
  "episodes": [
    {
      "episode_id": "robot-native/batch-001/attempt-001",
      "evidence_file": "evidence/episode-000000.json",
      "evidence_sha256": "13db0b545a2c4d02b4db6eb1c3c77fab01c4373afbc77f655f880fb207a3defc"
    }
  ],
  "splits_file": "splits.json",
  "splits_sha256": "5871e6ff112060f387be671ea47b556e1baaffb94d8df5851d0e231727a0a916"
}
)json";

const char *const kSplits = R"json(
{
  "schema_version": 1,
  "snapshot_id": "snapshot-native-adapters-001",
  "train": [
    "robot-native/batch-001/attempt-001"
  ],
  "val": [],
  "test": [],
  "synthetic_projection": true
}
)json";

const char *const kEvidence = R"json(
{
  "schema_version": 1,
  "episode_id": "robot-native/batch-001/attempt-001",
  "lerobot": {
    "package_id": "eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee",
    "version": 6,
    "episode_index": 0,
    "manifest_digest": "5555555555555555555555555555555555555555555555555555555555555555"
  },
  "annotation": {
    "package_id": "eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee",
    "package_version": 6,
    "file": "annotation/events.jsonl",
    "digest": "65e41828c165bb04330dae0f5dda2dbb8fd552c93fff635d857047525205ba5b"
  },
  "qc": {
    "package_id": "ffffffffffffffffffffffffffffffff",
    "version": 1,
    "source_package_id": "eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee",
    "source_version": 6,
    "episode_index": 0,
    "annotation_digest": "65e41828c165bb04330dae0f5dda2dbb8fd552c93fff635d857047525205ba5b",
    "report_blob_id": "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb",
    "report_sha256": "fd8fe52061b972a06b4ddf5f290dbb870c656b303340963551be6f276e8830cc",
    "versions": {
      "qc_rule_version": "synthetic-1"
    }
  },
  "review": {
    "schema_version": 2,
    "review_id": "77777777777777777777777777777777",
    "review_seq": 1,
    "package_id": "eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee",
    "episode_index": 0,
    "qc_ref": {
      "package_id": "ffffffffffffffffffffffffffffffff",
      "version": 1,
      "source_package_id": "eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee",
      "source_version": 6,
      "episode_index": 0,
      "annotation_digest": "65e41828c165bb04330dae0f5dda2dbb8fd552c93fff635d857047525205ba5b",
      "report_blob_id": "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb",
      "report_sha256": "fd8fe52061b972a06b4ddf5f290dbb870c656b303340963551be6f276e8830cc",
      "versions": {
        "qc_rule_version": "synthetic-1"
      }
    },
    "decision": "ACCEPT",
    "reviewer_id": "synthetic-reviewer",
    "created_at": "2026-11-11T00:00:00Z",
    "issue_resolutions": [
      {
        "issue_id": "addbaaec833aeaa89b742c97",
        "status": "verified",
        "reason": "synthetic review resolution"
      }
    ]
  }
}
)json";

const char *const kExpectedPackage = R"json(
{
  "schema_version": 1,
  "record_type": "platform_package",
  "native_id": "platform_package/dddddddddddddddddddddddddddddddd/v1/published",
  "subject": {
    "kind": "package",
    "id": "dddddddddddddddddddddddddddddddd",
    "version": 1,
    "digest": "4444444444444444444444444444444444444444444444444444444444444444"
  },
  "source_ref": null,
  "native_ref": {
    "kind": "PACKAGE_MANIFEST",
    "package_id": "dddddddddddddddddddddddddddddddd",
    "version": 1,
    "manifest_digest": "4444444444444444444444444444444444444444444444444444444444444444",
    "sha256": "638d161dc12d838cc7515b985a037da9a91871896b1c68607f99a9636149f9ae"
  },
  "source": {
    "path": "manifest.json",
    "sha256": "638d161dc12d838cc7515b985a037da9a91871896b1c68607f99a9636149f9ae",
    "locator": {
      "kind": "json_pointer",
      "value": ""
    }
  },
  "links": [
    {
      "type": "stored_as",
      "from": {
        "kind": "episode",
        "id": "robot-native/batch-001/attempt-001"
      },
      "to": {
        "kind": "package",
        "id": "dddddddddddddddddddddddddddddddd",
        "version": 1,
        "digest": "4444444444444444444444444444444444444444444444444444444444444444"
      },
      "scope": "RECORD",
      "input_roles": []
    }
  ],
  "gaps": []
}
)json";

const char *const kExpectedConversion = R"json(
{
  "schema_version": 1,
  "record_type": "platform_conversion",
  "native_id": "platform_conversion/eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee/v6/completed",
  "subject": {
    "kind": "package",
    "id": "eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee",
    "version": 6,
    "digest": "5555555555555555555555555555555555555555555555555555555555555555"
  },
  "source_ref": {
    "package_id": "eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee",
    "version": 6,
    "manifest_digest": "5555555555555555555555555555555555555555555555555555555555555555"
  },
  "native_ref": null,
  "source": {
    "path": "conversion/report.json",
    "sha256": "932cb8617fe959c7dfd26d3f890830393972dfcb13b4d05b180c266007756e90",
    "locator": {
      "kind": "json_pointer",
      "value": ""
    }
  },
  "links": [
    {
      "type": "converted_to",
      "from": {
        "kind": "package",
        "id": "dddddddddddddddddddddddddddddddd",
        "version": 1,
        "digest": "4444444444444444444444444444444444444444444444444444444444444444"
      },
      "to": {
        "kind": "package",
        "id": "eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee",
        "version": 6,
        "digest": "5555555555555555555555555555555555555555555555555555555555555555"
      },
      "scope": "RECORD",
      "input_roles": []
    },
    {
      "type": "derived_from",
      "from": {
        "kind": "derived_episode",
        "id": "eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee",
        "version": 6,
        "episode_index": 0,
        "digest": "5555555555555555555555555555555555555555555555555555555555555555"
      },
      "to": {
        "kind": "episode",
        "id": "robot-native/batch-001/attempt-001"
      },
      "scope": "RECORD",
      "input_roles": []
    },
    {
      "type": "materialized_in",
      "from": {
        "kind": "derived_episode",
        "id": "eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee",
        "version": 6,
        "episode_index": 0,
        "digest": "5555555555555555555555555555555555555555555555555555555555555555"
      },
      "to": {
        "kind": "package",
        "id": "eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee",
        "version": 6,
        "digest": "5555555555555555555555555555555555555555555555555555555555555555"
      },
      "scope": "RECORD",
      "input_roles": []
    }
  ],
  "gaps": [
    {
      "field": "source_frame_map",
      "reason": "NOT_RECORDED"
    },
    {
      "field": "source_time_range",
      "reason": "NOT_RECORDED"
    }
  ]
}
)json";

const char *const kExpectedAnnotation = R"json(
{
  "schema_version": 1,
  "record_type": "platform_annotation",
  "native_id": "platform_annotation/eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee/v6/episode/0/submitted",
  "subject": {
    "kind": "annotation",
    "id": "eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee",
    "version": 6,
    "episode_index": 0,
    "digest": "65e41828c165bb04330dae0f5dda2dbb8fd552c93fff635d857047525205ba5b"
  },
  "source_ref": {
    "package_id": "eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee",
    "version": 6,
    "manifest_digest": "5555555555555555555555555555555555555555555555555555555555555555"
  },
  "native_ref": null,
  "source": {
    "path": "annotation/events.jsonl",
    "sha256": "65e41828c165bb04330dae0f5dda2dbb8fd552c93fff635d857047525205ba5b",
    "locator": {
      "kind": "jsonl_line",
      "value": 1
    }
  },
  "links": [
    {
      "type": "annotated_as",
      "from": {
        "kind": "derived_episode",
        "id": "eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee",
        "version": 6,
        "episode_index": 0,
        "digest": "5555555555555555555555555555555555555555555555555555555555555555"
      },
      "to": {
        "kind": "annotation",
        "id": "eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee",
        "version": 6,
        "episode_index": 0,
        "digest": "65e41828c165bb04330dae0f5dda2dbb8fd552c93fff635d857047525205ba5b"
      },
      "scope": "RECORD",
      "input_roles": []
    }
  ],
  "gaps": []
}
)json";

const char *const kExpectedQc = R"json(
{
  "schema_version": 1,
  "record_type": "platform_qc",
  "native_id": "platform_qc/ffffffffffffffffffffffffffffffff/v1/episode/0/completed",
  "subject": {
    "kind": "qc",
    "id": "ffffffffffffffffffffffffffffffff",
    "version": 1,
    "episode_index": 0,
    "digest": "7a250b040e15735055d509ae0c0b2bba9a16794466a17f7c602cbae25af63842"
  },
  "source_ref": {
    "package_id": "ffffffffffffffffffffffffffffffff",
    "version": 1,
    "manifest_digest": "6666666666666666666666666666666666666666666666666666666666666666"
  },
  "native_ref": null,
  "source": {
    "path": "qc/episodes/000000.json",
    "sha256": "fd8fe52061b972a06b4ddf5f290dbb870c656b303340963551be6f276e8830cc",
    "locator": {
      "kind": "json_pointer",
      "value": ""
    }
  },
  "links": [
    {
      "type": "checked_by",
      "from": {
        "kind": "annotation",
        "id": "eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee",
        "version": 6,
        "episode_index": 0,
        "digest": "65e41828c165bb04330dae0f5dda2dbb8fd552c93fff635d857047525205ba5b"
      },
      "to": {
        "kind": "qc",
        "id": "ffffffffffffffffffffffffffffffff",
        "version": 1,
        "episode_index": 0,
        "digest": "7a250b040e15735055d509ae0c0b2bba9a16794466a17f7c602cbae25af63842"
      },
      "scope": "RECORD",
      "input_roles": []
    }
  ],
  "gaps": []
}
)json";

const char *const kExpectedReview = R"json(
{
  "schema_version": 1,
  "record_type": "platform_review",
  "native_id": "platform_review/77777777777777777777777777777777/seq1",
  "subject": {
    "kind": "review",
    "id": "77777777777777777777777777777777"
  },
  "source_ref": null,
  "native_ref": {
    "kind": "WORKFLOW_HISTORY",
    "package_id": "eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee",
    "episode_index": 0,
    "review_id": "77777777777777777777777777777777",
    "review_seq": 1,
    "sha256": "20821ab0bc4e27fd37b94294436935a061ebef0bd1838266e711318e394805c4"
  },
  "source": {
    "path": "workflow/reviews/77777777777777777777777777777777.json",
    "sha256": "20821ab0bc4e27fd37b94294436935a061ebef0bd1838266e711318e394805c4",
    "locator": {
      "kind": "json_pointer",
      "value": ""
    }
  },
  "links": [
    {
      "type": "reviewed_by",
      "from": {
        "kind": "qc",
        "id": "ffffffffffffffffffffffffffffffff",
        "version": 1,
        "episode_index": 0,
        "digest": "7a250b040e15735055d509ae0c0b2bba9a16794466a17f7c602cbae25af63842"
      },
      "to": {
        "kind": "review",
        "id": "77777777777777777777777777777777"
      },
      "scope": "RECORD",
      "input_roles": []
    }
  ],
  "gaps": []
}
)json";

const char *const kExpectedSnapshot = R"json(
{
  "schema_version": 1,
  "record_type": "platform_snapshot",
  "native_id": "platform_snapshot/snapshot-native-adapters-001/frozen",
  "subject": {
    "kind": "snapshot",
    "id": "snapshot-native-adapters-001",
    "digest": "881ca2ec1d7f51acd6143fa079f3ed1555147b9e3a9e168d3ff9766f3d810f3f"
  },
  "source_ref": null,
  "native_ref": {
    "kind": "SNAPSHOT_EXPORT",
    "snapshot_id": "snapshot-native-adapters-001",
    "sha256": "881ca2ec1d7f51acd6143fa079f3ed1555147b9e3a9e168d3ff9766f3d810f3f"
  },
  "source": {
    "path": "snapshot.json",
    "sha256": "881ca2ec1d7f51acd6143fa079f3ed1555147b9e3a9e168d3ff9766f3d810f3f",
    "locator": {
      "kind": "json_pointer",
      "value": ""
    }
  },
  "links": [
    {
      "type": "snapshot_contains",
      "from": {
        "kind": "snapshot",
        "id": "snapshot-native-adapters-001",
        "digest": "881ca2ec1d7f51acd6143fa079f3ed1555147b9e3a9e168d3ff9766f3d810f3f"
      },
      "to": {
        "kind": "derived_episode",
        "id": "eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee",
        "version": 6,
        "episode_index": 0,
        "digest": "5555555555555555555555555555555555555555555555555555555555555555"
      },
      "scope": "RECORD",
      "input_roles": []
    },
    {
      "type": "snapshot_uses_evidence",
      "from": {
        "kind": "snapshot",
        "id": "snapshot-native-adapters-001",
        "digest": "881ca2ec1d7f51acd6143fa079f3ed1555147b9e3a9e168d3ff9766f3d810f3f"
      },
      "to": {
        "kind": "annotation",
        "id": "eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee",
        "version": 6,
        "episode_index": 0,
        "digest": "65e41828c165bb04330dae0f5dda2dbb8fd552c93fff635d857047525205ba5b"
      },
      "scope": "RECORD",
      "input_roles": [
        "ADMISSION"
      ]
    },
    {
      "type": "snapshot_uses_evidence",
      "from": {
        "kind": "snapshot",
        "id": "snapshot-native-adapters-001",
        "digest": "881ca2ec1d7f51acd6143fa079f3ed1555147b9e3a9e168d3ff9766f3d810f3f"
      },
      "to": {
        "kind": "qc",
        "id": "ffffffffffffffffffffffffffffffff",
        "version": 1,
        "episode_index": 0,
        "digest": "7a250b040e15735055d509ae0c0b2bba9a16794466a17f7c602cbae25af63842"
      },
      "scope": "RECORD",
      "input_roles": [
        "ADMISSION"
      ]
    },
    {
      "type": "snapshot_uses_evidence",
      "from": {
        "kind": "snapshot",
        "id": "snapshot-native-adapters-001",
        "digest": "881ca2ec1d7f51acd6143fa079f3ed1555147b9e3a9e168d3ff9766f3d810f3f"
      },
      "to": {
        "kind": "review",
        "id": "77777777777777777777777777777777"
      },
      "scope": "RECORD",
      "input_roles": [
        "ADMISSION"
      ]
    }
  ],
  "gaps": []
}
)json";


constexpr char kProjectId[] = "11111111111111111111111111111111";
constexpr char kIdD[] = "dddddddddddddddddddddddddddddddd";
constexpr char kIdE[] = "eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee";
constexpr char kIdF[] = "ffffffffffffffffffffffffffffffff";
constexpr char kReviewId[] = "77777777777777777777777777777777";
constexpr char kDigA[] = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
constexpr char kDig4[] = "4444444444444444444444444444444444444444444444444444444444444444";
constexpr char kDig5[] = "5555555555555555555555555555555555555555555555555555555555555555";
constexpr char kDig6[] = "6666666666666666666666666666666666666666666666666666666666666666";
constexpr char kDigF[] = "ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff";
constexpr char kManifestSha[] = "638d161dc12d838cc7515b985a037da9a91871896b1c68607f99a9636149f9ae";
constexpr char kReportSha[] = "932cb8617fe959c7dfd26d3f890830393972dfcb13b4d05b180c266007756e90";
constexpr char kAnnotationSha[] =
    "65e41828c165bb04330dae0f5dda2dbb8fd552c93fff635d857047525205ba5b";
constexpr char kQcFileSha[] = "fd8fe52061b972a06b4ddf5f290dbb870c656b303340963551be6f276e8830cc";
constexpr char kQcDigest[] = "7a250b040e15735055d509ae0c0b2bba9a16794466a17f7c602cbae25af63842";
constexpr char kReviewSha[] = "20821ab0bc4e27fd37b94294436935a061ebef0bd1838266e711318e394805c4";
constexpr char kSnapshotSha[] = "881ca2ec1d7f51acd6143fa079f3ed1555147b9e3a9e168d3ff9766f3d810f3f";
constexpr char kSplitsSha[] = "5871e6ff112060f387be671ea47b556e1baaffb94d8df5851d0e231727a0a916";
constexpr char kEvidenceSha[] = "13db0b545a2c4d02b4db6eb1c3c77fab01c4373afbc77f655f880fb207a3defc";
constexpr char kEpisodeId[] = "robot-native/batch-001/attempt-001";

// 规范向量索引 native-adapter-cases.json 中的期望摘要与节点身份。
constexpr char kPackageRecordSha[] =
    "d3b9188bdb6735228077b0f66fb86f04ce141de2287d4e8fc14df623c7860b9c";
constexpr char kPackageEvidenceId[] = "e014d0d650725c6da00f013aafbf566e";
constexpr char kPackageNodeId[] = "5067f50b3bbda3a4a4b8bd8323926afa";
constexpr char kConversionRecordSha[] =
    "8dc0d64d9c6406c38644703a80ae81fdf5b3534c44b8564d2d115503d5353c13";
constexpr char kConversionEvidenceId[] = "84dbe66dfe13ff1216058190b9e5cb68";
constexpr char kConversionNodeId[] = "11a67be91863e7b1634b37bfcbc9dabb";
constexpr char kAnnotationRecordSha[] =
    "22259e613e37a2de6e6808d7235acb6340355dc2ce9303865458cf27f4376eb2";
constexpr char kAnnotationEvidenceId[] = "67f4db2ac040878e822c7dd3d211c30c";
constexpr char kAnnotationNodeId[] = "e837fae1d42bc8967297fd3f69b98d86";
constexpr char kQcRecordSha[] = "e4a197b037f6b55439a30733f3eee567c25a9d28ed00590cd95cd6615ab2c71d";
constexpr char kQcEvidenceId[] = "6af919caef2c4c7bfefa96ab47bb6349";
constexpr char kQcNodeId[] = "449f51a4d596cb1291b59ac76f1194c3";
constexpr char kReviewRecordSha[] =
    "82ecd0a8d8fc75fa1b322a19c933f56a87991e1781d0ac0da97187514f0ab981";
constexpr char kReviewEvidenceId[] = "eb4b43a2fd573c8bf3c7f85b338a9f53";
constexpr char kReviewNodeId[] = "0907908e35994fe0bb9f628e7c838583";
constexpr char kSnapshotRecordSha[] =
    "175d76316d2b16c39415fa4a58cd7c000cecfea99cfe83af12ebfd79714bbff4";
constexpr char kSnapshotEvidenceId[] = "6ec34ef3c7dbaee001fabd9ff43972f4";
constexpr char kSnapshotNodeId[] = "e0b274c1bbaf77a302c90be59b955300";

// ---------------------------------------------------------------------------
// 断言辅助
// ---------------------------------------------------------------------------

void checkFactBasics(const Json &jsFact, const char *szRecordType,
                     const std::string &strWhat) {
    std::string strError;
    check(validateNativeFact(jsFact, strError),
          strWhat + " 通过 validateNativeFact：" + strError);
    check(jsFact["schema_version"] == 1, strWhat + " schema_version 为 1");
    check(jsFact["record_type"] == std::string(szRecordType), strWhat + " record_type 正确");
    const bool bHasSourceRef = !jsFact["source_ref"].is_null();
    const bool bHasNativeRef = !jsFact["native_ref"].is_null();
    check(bHasSourceRef != bHasNativeRef, strWhat + " source_ref 与 native_ref 恰有一个");
    const std::string strNativeId = jsFact["native_id"].get<std::string>();
    check(!strNativeId.empty() && strNativeId.size() <= 256,
          strWhat + " native_id 在 business_id 上限内");
    check(jsFact["links"].size() <= 100, strWhat + " links 不超过单事实容量");
}

void checkLink(const Json &jsFact, size_t nIndex, const char *szType, const Json &jsFrom,
               const Json &jsTo, const Json &jsRoles, const std::string &strWhat) {
    const Json &jsLinks = jsFact["links"];
    const std::string strPrefix = strWhat + " links[" + std::to_string(nIndex) + "]";
    check(nIndex < jsLinks.size(), strPrefix + " 存在");
    if (nIndex >= jsLinks.size()) {
        return;
    }
    const Json &jsLink = jsLinks[nIndex];
    check(jsLink["type"] == std::string(szType), strPrefix + " 关系类型");
    check(sp::canonicalJson(jsLink["from"]) == sp::canonicalJson(jsFrom), strPrefix + " from");
    check(sp::canonicalJson(jsLink["to"]) == sp::canonicalJson(jsTo), strPrefix + " to");
    check(jsLink["scope"] == "RECORD", strPrefix + " scope 为 RECORD");
    check(sp::canonicalJson(jsLink["input_roles"]) == sp::canonicalJson(jsRoles),
          strPrefix + " input_roles");
}

void checkGap(const Json &jsFact, const std::string &strField, const std::string &strReason,
              const std::string &strWhat) {
    bool bFound = false;
    for (const Json &jsGap : jsFact["gaps"]) {
        if (jsGap["field"] == strField && jsGap["reason"] == strReason) {
            bFound = true;
        }
    }
    check(bFound, strWhat + " 记录 gap " + strField + "/" + strReason);
}

void checkIdentity(const Json &jsFact, const char *szRecordType, const char *szRecordSha,
                   const char *szEvidenceId, const char *szNodeId,
                   const std::string &strWhat) {
    const std::string strRecordSha = recordSha256(jsFact);
    check(strRecordSha == szRecordSha, strWhat + " record_sha256 与规范索引一致");
    const std::string strNativeId = jsFact["native_id"].get<std::string>();
    check(evidenceId(kProjectId, std::string("platform/") + szRecordType, strNativeId,
                     strRecordSha) == szEvidenceId,
          strWhat + " evidence_id 与规范索引一致");
    check(nodeId(kProjectId, jsFact["subject"]) == szNodeId,
          strWhat + " subject node_id 与规范索引一致");
}

void checkEquals(const Json &jsFact, const Json &jsExpected, const std::string &strWhat) {
    check(sp::canonicalJson(jsFact) == sp::canonicalJson(jsExpected),
          strWhat + " 与规范向量逐字节一致");
}

// ---------------------------------------------------------------------------
// 引用与上下文
// ---------------------------------------------------------------------------

Json packageRefJson(const char *szId, uint64_t u64Version, const char *szDigest) {
    return Json{{"kind", "package"},
                {"id", szId},
                {"version", u64Version},
                {"digest", szDigest}};
}

Json episodeRefJson(const char *szId) {
    return Json{{"kind", "episode"}, {"id", szId}};
}

Json derivedRefJson(const char *szId, uint64_t u64Version, uint64_t u64EpisodeIndex,
                    const char *szDigest) {
    return Json{{"kind", "derived_episode"},
                {"id", szId},
                {"version", u64Version},
                {"episode_index", u64EpisodeIndex},
                {"digest", szDigest}};
}

Json annotationRefJson(const char *szId, uint64_t u64Version, uint64_t u64EpisodeIndex,
                       const char *szDigest) {
    return Json{{"kind", "annotation"},
                {"id", szId},
                {"version", u64Version},
                {"episode_index", u64EpisodeIndex},
                {"digest", szDigest}};
}

Json qcRefJson(const char *szId, uint64_t u64Version, uint64_t u64EpisodeIndex,
               const char *szDigest) {
    return Json{{"kind", "qc"},
                {"id", szId},
                {"version", u64Version},
                {"episode_index", u64EpisodeIndex},
                {"digest", szDigest}};
}

Json emptyRoles() { return Json::array(); }

Json admissionRoles() { return Json::array({"ADMISSION"}); }

AdapterContext baseContext() {
    AdapterContext ctx;
    const Json jsContext = parse(kSourceContext);
    ctx.m_jsEpisodeMap = jsContext["ingest_mapping"];
    ctx.m_jsConversionSources = jsContext["conversion"];
    ctx.m_jsSourceSha256 = Json::object();
    ctx.m_jsSourceSha256["conversion/report.json"] = kReportSha;
    ctx.m_jsSourceSha256["annotation/events.jsonl"] = kAnnotationSha;
    ctx.m_jsSourceSha256["qc/episodes/000000.json"] = kQcFileSha;
    ctx.m_jsSourceSha256["snapshot.json"] = kSnapshotSha;
    ctx.m_jsSourceSha256["splits.json"] = kSplitsSha;
    ctx.m_jsSourceSha256["evidence/episode-000000.json"] = kEvidenceSha;
    ctx.m_jsSnapshotEvidence = Json::object();
    ctx.m_jsSnapshotEvidence["evidence/episode-000000.json"] = parse(kEvidence);
    ctx.m_jsEvidenceRefs = Json::object();
    ctx.m_jsEvidenceRefs["annotation/eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee/v6/episode/0"] =
        annotationRefJson(kIdE, 6, 0, kAnnotationSha);
    ctx.m_jsEvidenceRefs["qc/ffffffffffffffffffffffffffffffff/v1/episode/0"] =
        qcRefJson(kIdF, 1, 0, kQcDigest);
    return ctx;
}

Json packageMeta() {
    return Json{{"package_id", kIdD}, {"version", 1}, {"digest", kDig4}};
}

Json conversionResultRef() { return parse(kSourceContext)["conversion"]["result_ref"]; }

Json annotationSubmission() { return parse(kSourceContext)["annotation_submission"]; }

Json qcAnnotationRef() { return parse(kSourceContext)["qc_ref"]; }

Json longReviewId() { return Json(std::string(256, 'a')); }

// ---------------------------------------------------------------------------
// platform_package
// ---------------------------------------------------------------------------

void testPlatformPackage() {
    const AdapterContext ctx = baseContext();
    Json jsFact;
    std::string strError;
    const bool bOk =
        projectPlatformPackage(packageMeta(), parse(kManifest), ctx, jsFact, strError);
    check(bOk, "package 投影成功：" + strError);
    if (!bOk) {
        return;
    }
    const Json jsExpected = parse(kExpectedPackage);
    checkFactBasics(jsFact, "platform_package", "package");
    check(jsFact["native_id"] == std::string("platform_package/") + kIdD + "/v1/published",
          "package native_id 格式");
    check(sp::canonicalJson(jsFact["subject"]) == sp::canonicalJson(jsExpected["subject"]),
          "package subject 与向量一致");
    check(sp::canonicalJson(jsFact["native_ref"]) ==
              sp::canonicalJson(jsExpected["native_ref"]),
          "package native_ref 与向量一致");
    check(sp::canonicalJson(jsFact["source"]) == sp::canonicalJson(jsExpected["source"]),
          "package source 与向量一致");
    check(jsFact["source_ref"].is_null(), "package source_ref 为 null");
    check(jsFact["links"].size() == 1, "package 只有一条 stored_as");
    checkLink(jsFact, 0, "stored_as", episodeRefJson(kEpisodeId),
              packageRefJson(kIdD, 1, kDig4), emptyRoles(), "package");
    check(jsFact["gaps"].empty(), "package 无 gap");
    checkEquals(jsFact, jsExpected, "package");
    checkIdentity(jsFact, "platform_package", kPackageRecordSha, kPackageEvidenceId,
                  kPackageNodeId, "package");

    Json jsSecond;
    std::string strSecondError;
    const bool bSecond =
        projectPlatformPackage(packageMeta(), parse(kManifest), ctx, jsSecond, strSecondError);
    check(bSecond && sp::canonicalJson(jsSecond) == sp::canonicalJson(jsFact),
          "package 重复投影逐字节一致");

    // 缺失映射：不按文件名猜测 episode，只登记 gap。
    AdapterContext ctxMissing = ctx;
    ctxMissing.m_jsEpisodeMap = Json::array();
    Json jsMissing;
    check(projectPlatformPackage(packageMeta(), parse(kManifest), ctxMissing, jsMissing,
                                 strError),
          "package 缺映射仍可投影：" + strError);
    check(jsMissing["links"].empty(), "package 缺映射不建 stored_as");
    checkGap(jsMissing, "entries[0].episode_id", "REFERENCE_MISSING", "package 缺映射");

    // 同一路径映射到不同 episode：歧义只登记 gap。
    AdapterContext ctxAmbiguous = ctx;
    ctxAmbiguous.m_jsEpisodeMap = Json::array();
    ctxAmbiguous.m_jsEpisodeMap.push_back(
        Json{{"path", "raw/episode.hdf5"}, {"episode_id", "episode/a"}});
    ctxAmbiguous.m_jsEpisodeMap.push_back(
        Json{{"path", "raw/episode.hdf5"}, {"episode_id", "episode/b"}});
    Json jsAmbiguous;
    check(projectPlatformPackage(packageMeta(), parse(kManifest), ctxAmbiguous, jsAmbiguous,
                                 strError),
          "package 歧义映射仍可投影：" + strError);
    check(jsAmbiguous["links"].empty(), "package 歧义映射不建 stored_as");
    checkGap(jsAmbiguous, "entries[0].episode_id", "AMBIGUOUS_REFERENCE", "package 歧义映射");

    // 仅摘要映射：仍要求显式 episode_id。
    AdapterContext ctxSha = ctx;
    ctxSha.m_jsEpisodeMap = Json::array();
    ctxSha.m_jsEpisodeMap.push_back(
        Json{{"file_sha256", kDigA}, {"episode_id", "episode/sha"}});
    Json jsSha;
    check(projectPlatformPackage(packageMeta(), parse(kManifest), ctxSha, jsSha, strError),
          "package 摘要映射可投影：" + strError);
    check(jsSha["links"].size() == 1 && jsSha["links"][0]["from"]["id"] == "episode/sha",
          "package 摘要映射命中 episode");

    // 对象键映射：键为 Manifest 路径。
    AdapterContext ctxKeyed = ctx;
    ctxKeyed.m_jsEpisodeMap = Json{{"raw/episode.hdf5", "episode/keyed"}};
    Json jsKeyed;
    check(projectPlatformPackage(packageMeta(), parse(kManifest), ctxKeyed, jsKeyed, strError),
          "package 对象键映射可投影：" + strError);
    check(jsKeyed["links"].size() == 1 && jsKeyed["links"][0]["from"]["id"] == "episode/keyed",
          "package 对象键映射命中 episode");

    // 映射指向其他包版本：不建立已入库边。
    AdapterContext ctxOtherPackage = ctx;
    ctxOtherPackage.m_jsEpisodeMap = Json::array();
    ctxOtherPackage.m_jsEpisodeMap.push_back(Json{
        {"path", "raw/episode.hdf5"},
        {"episode_id", "episode/other"},
        {"package_ref", Json{{"package_id", kIdE}, {"version", 9}, {"manifest_digest", kDig5}}}});
    Json jsOther;
    check(projectPlatformPackage(packageMeta(), parse(kManifest), ctxOtherPackage, jsOther,
                                 strError),
          "package 他包映射仍可投影：" + strError);
    check(jsOther["links"].empty(), "package 他包映射不建 stored_as");
    checkGap(jsOther, "entries[0].episode_id", "REFERENCE_MISSING", "package 他包映射");
}

// ---------------------------------------------------------------------------
// platform_conversion
// ---------------------------------------------------------------------------

void checkConversionLinks(const Json &jsFact) {
    checkLink(jsFact, 0, "converted_to", packageRefJson(kIdD, 1, kDig4),
              packageRefJson(kIdE, 6, kDig5), emptyRoles(), "conversion");
    checkLink(jsFact, 1, "derived_from", derivedRefJson(kIdE, 6, 0, kDig5),
              episodeRefJson(kEpisodeId), emptyRoles(), "conversion");
    checkLink(jsFact, 2, "materialized_in", derivedRefJson(kIdE, 6, 0, kDig5),
              packageRefJson(kIdE, 6, kDig5), emptyRoles(), "conversion");
}

void testPlatformConversion() {
    const AdapterContext ctx = baseContext();
    const Json jsReport = parse(kConversionReport);
    Json jsFact;
    std::string strError;
    const bool bOk = projectPlatformConversion(jsReport, conversionResultRef(), ctx, jsFact,
                                               strError);
    check(bOk, "conversion 投影成功：" + strError);
    if (!bOk) {
        return;
    }
    const Json jsExpected = parse(kExpectedConversion);
    checkFactBasics(jsFact, "platform_conversion", "conversion");
    check(jsFact["native_id"] == std::string("platform_conversion/") + kIdE + "/v6/completed",
          "conversion native_id 格式");
    check(sp::canonicalJson(jsFact["subject"]) == sp::canonicalJson(jsExpected["subject"]),
          "conversion subject 与向量一致");
    check(sp::canonicalJson(jsFact["source_ref"]) ==
              sp::canonicalJson(jsExpected["source_ref"]),
          "conversion source_ref 与向量一致");
    check(sp::canonicalJson(jsFact["source"]) == sp::canonicalJson(jsExpected["source"]),
          "conversion source 与向量一致");
    check(jsFact["native_ref"].is_null(), "conversion native_ref 为 null");
    check(jsFact["links"].size() == 3, "conversion 有三条关系");
    checkConversionLinks(jsFact);
    check(jsFact["gaps"].size() == 2, "conversion 有两条未记录 gap");
    checkGap(jsFact, "source_frame_map", "NOT_RECORDED", "conversion");
    checkGap(jsFact, "source_time_range", "NOT_RECORDED", "conversion");
    check(sp::canonicalJson(jsFact["gaps"]) == sp::canonicalJson(jsExpected["gaps"]),
          "conversion gaps 与向量一致");
    checkEquals(jsFact, jsExpected, "conversion");
    checkIdentity(jsFact, "platform_conversion", kConversionRecordSha, kConversionEvidenceId,
                  kConversionNodeId, "conversion");

    // 失败任务必须拒绝，不伪造 converted_to。
    Json jsFailed = jsReport;
    jsFailed["status"] = "FAILED";
    Json jsIgnored;
    check(!projectPlatformConversion(jsFailed, conversionResultRef(), ctx, jsIgnored, strError),
          "conversion 拒绝失败状态报告");
    AdapterContext ctxFailed = ctx;
    ctxFailed.m_jsConversionSources["state"] = "FAILED";
    check(!projectPlatformConversion(jsReport, conversionResultRef(), ctxFailed, jsIgnored,
                                     strError),
          "conversion 拒绝失败上下文状态");

    // 报告声明的来源摘要必须与冻结 source_ref 一致；畸形/矛盾别名直接拒绝。
    Json jsWrongDigest = jsReport;
    jsWrongDigest["source"]["manifest_digest"] = std::string(64, '9');
    check(!projectPlatformConversion(jsWrongDigest, conversionResultRef(), ctx, jsIgnored,
                                     strError),
          "conversion 拒绝与冻结来源不一致的 manifest_digest");
    Json jsMalformedDigest = jsReport;
    jsMalformedDigest["source"]["digest"] = "not-a-sha";
    check(!projectPlatformConversion(jsMalformedDigest, conversionResultRef(), ctx, jsIgnored,
                                     strError),
          "conversion 拒绝畸形摘要别名");
    Json jsConflictingDigest = jsReport;
    jsConflictingDigest["source"]["manifest_digest"] = kDig4;
    jsConflictingDigest["source"]["digest"] = std::string(64, '9');
    check(!projectPlatformConversion(jsConflictingDigest, conversionResultRef(), ctx, jsIgnored,
                                     strError),
          "conversion 拒绝互相矛盾的摘要别名");

    // 映射歧义：不建 derived_from/materialized_in。
    AdapterContext ctxAmbiguous = ctx;
    ctxAmbiguous.m_jsEpisodeMap = Json::array();
    ctxAmbiguous.m_jsEpisodeMap.push_back(
        Json{{"path", "raw/episode.hdf5"}, {"episode_id", "episode/a"}});
    ctxAmbiguous.m_jsEpisodeMap.push_back(
        Json{{"path", "raw/episode.hdf5"}, {"episode_id", "episode/b"}});
    Json jsAmbiguous;
    check(projectPlatformConversion(jsReport, conversionResultRef(), ctxAmbiguous, jsAmbiguous,
                                    strError),
          "conversion 歧义映射仍可投影：" + strError);
    check(jsAmbiguous["links"].size() == 1, "conversion 歧义映射只保留 converted_to");
    checkGap(jsAmbiguous, "episode_map[0].episode_id", "AMBIGUOUS_REFERENCE",
             "conversion 歧义映射");

    // 缺失映射：逐集断点保留 gap。
    AdapterContext ctxMissing = ctx;
    ctxMissing.m_jsEpisodeMap = Json::array();
    Json jsMissing;
    check(projectPlatformConversion(jsReport, conversionResultRef(), ctxMissing, jsMissing,
                                    strError),
          "conversion 缺映射仍可投影：" + strError);
    check(jsMissing["links"].size() == 1, "conversion 缺映射只保留 converted_to");
    checkGap(jsMissing, "episode_map[0].episode_id", "REFERENCE_MISSING", "conversion 缺映射");

    // 兼容旧报告：顶层 episode_map。
    Json jsLegacy = jsReport;
    const Json jsLegacyMap = jsLegacy["provenance"]["episode_map"];
    jsLegacy["provenance"].erase("episode_map");
    jsLegacy["episode_map"] = jsLegacyMap;
    Json jsLegacyFact;
    check(projectPlatformConversion(jsLegacy, conversionResultRef(), ctx, jsLegacyFact,
                                   strError),
          "conversion 顶层 episode_map 可投影：" + strError);
    check(jsLegacyFact["links"].size() == 3, "conversion 顶层 episode_map 建三条关系");

    // 源包摘要未知：不伪造 converted_to，只保留 gap。
    AdapterContext ctxNoSource = ctx;
    ctxNoSource.m_jsConversionSources.erase("source_ref");
    ctxNoSource.m_jsEpisodeMap = Json::array();
    ctxNoSource.m_jsEpisodeMap.push_back(
        Json{{"path", "raw/episode.hdf5"}, {"episode_id", kEpisodeId}});
    Json jsNoSource;
    check(projectPlatformConversion(jsReport, conversionResultRef(), ctxNoSource, jsNoSource,
                                    strError),
          "conversion 缺源摘要仍可投影：" + strError);
    check(jsNoSource["links"].size() == 2, "conversion 缺源摘要不建 converted_to");
    checkGap(jsNoSource, "converted_to.source_digest", "REFERENCE_MISSING",
             "conversion 缺源摘要");

    // 上下文缺 state 不否定已成功的报告。
    AdapterContext ctxNoState = ctx;
    ctxNoState.m_jsConversionSources.erase("state");
    Json jsNoState;
    check(projectPlatformConversion(jsReport, conversionResultRef(), ctxNoState, jsNoState,
                                    strError),
          "conversion 上下文缺 state 仍可投影：" + strError);
}

// ---------------------------------------------------------------------------
// platform_annotation
// ---------------------------------------------------------------------------

void testPlatformAnnotation() {
    const AdapterContext ctx = baseContext();
    Json jsFact;
    std::string strError;
    const bool bOk = projectPlatformAnnotation(annotationSubmission(), parse(kAnnotationEntry),
                                               ctx, jsFact, strError);
    check(bOk, "annotation 投影成功：" + strError);
    if (!bOk) {
        return;
    }
    const Json jsExpected = parse(kExpectedAnnotation);
    checkFactBasics(jsFact, "platform_annotation", "annotation");
    check(jsFact["native_id"] ==
              std::string("platform_annotation/") + kIdE + "/v6/episode/0/submitted",
          "annotation native_id 格式");
    check(sp::canonicalJson(jsFact["subject"]) == sp::canonicalJson(jsExpected["subject"]),
          "annotation subject 与向量一致");
    check(sp::canonicalJson(jsFact["source_ref"]) ==
              sp::canonicalJson(jsExpected["source_ref"]),
          "annotation source_ref 与向量一致");
    check(sp::canonicalJson(jsFact["source"]) == sp::canonicalJson(jsExpected["source"]),
          "annotation source 与向量一致");
    check(jsFact["source"]["sha256"] == kAnnotationSha, "annotation 源摘要为 JSONL 字节摘要");
    check(jsFact["native_ref"].is_null(), "annotation native_ref 为 null");
    check(jsFact["links"].size() == 1, "annotation 只有一条 annotated_as");
    checkLink(jsFact, 0, "annotated_as", derivedRefJson(kIdE, 6, 0, kDig5),
              annotationRefJson(kIdE, 6, 0, kAnnotationSha), emptyRoles(), "annotation");
    check(jsFact["gaps"].empty(), "annotation 无 gap");
    checkEquals(jsFact, jsExpected, "annotation");
    checkIdentity(jsFact, "platform_annotation", kAnnotationRecordSha, kAnnotationEvidenceId,
                  kAnnotationNodeId, "annotation");

    // 选中行 episode_index 不一致：不建立 annotated_as。
    Json jsOtherEntry = parse(kAnnotationEntry);
    jsOtherEntry["episode_index"] = 1;
    Json jsOtherFact;
    check(projectPlatformAnnotation(annotationSubmission(), jsOtherEntry, ctx, jsOtherFact,
                                    strError),
          "annotation 行集不一致仍可投影：" + strError);
    check(jsOtherFact["links"].empty(), "annotation 行集不一致不建 annotated_as");
    checkGap(jsOtherFact, "episode_index", "VALUE_MISMATCH", "annotation 行集不一致");

    // 源文件字节摘要与标注摘要不一致：保留事实并记录口径 gap。
    AdapterContext ctxBadSha = ctx;
    ctxBadSha.m_jsSourceSha256["annotation/events.jsonl"] = kDigF;
    Json jsBadSha;
    check(projectPlatformAnnotation(annotationSubmission(), parse(kAnnotationEntry), ctxBadSha,
                                    jsBadSha, strError),
          "annotation 摘要口径不一致仍可投影：" + strError);
    check(jsBadSha["links"].size() == 1, "annotation 摘要口径不一致仍保留 annotated_as");
    check(jsBadSha["source"]["sha256"] == kDigF, "annotation 源摘要改用原始字节摘要");
    checkGap(jsBadSha, "annotation_digest", "DIGEST_MISMATCH", "annotation 摘要口径不一致");

    // 显式 JSONL 行号。
    Json jsLineEntry = parse(kAnnotationEntry);
    jsLineEntry["line"] = 5;
    Json jsLineFact;
    check(projectPlatformAnnotation(annotationSubmission(), jsLineEntry, ctx, jsLineFact,
                                    strError),
          "annotation 指定行号可投影：" + strError);
    check(jsLineFact["source"]["locator"]["value"] == 5, "annotation 行定位取显式行号");

    // 非 1 的 JSONL schema_version 拒绝。
    Json jsBadSchema = parse(kAnnotationEntry);
    jsBadSchema["schema_version"] = 2;
    Json jsIgnored;
    check(!projectPlatformAnnotation(annotationSubmission(), jsBadSchema, ctx, jsIgnored,
                                     strError),
          "annotation 拒绝非 1 的 schema_version");

    // 缺固定包版本摘要且上下文无法补齐：拒绝。
    AdapterContext ctxNoConversion = ctx;
    ctxNoConversion.m_jsConversionSources = Json::object();
    check(!projectPlatformAnnotation(annotationSubmission(), parse(kAnnotationEntry),
                                     ctxNoConversion, jsIgnored, strError),
          "annotation 缺固定包版本摘要被拒绝");

    // 标注身份自带 manifest_digest 时不依赖转换上下文。
    Json jsVersion = annotationSubmission();
    jsVersion["manifest_digest"] = kDig5;
    Json jsExplicit;
    check(projectPlatformAnnotation(jsVersion, parse(kAnnotationEntry), ctxNoConversion,
                                    jsExplicit, strError),
          "annotation 显式固定包摘要可投影：" + strError);
    check(jsExplicit["source_ref"]["manifest_digest"] == kDig5,
          "annotation 显式固定包摘要生效");
}

// ---------------------------------------------------------------------------
// platform_qc
// ---------------------------------------------------------------------------

void testPlatformQc() {
    const AdapterContext ctx = baseContext();
    const Json jsIndex = parse(kQcIndex);
    const Json jsEpisode = parse(kQcEpisode);
    Json jsFact;
    std::string strError;
    const bool bOk =
        projectPlatformQc(jsIndex, jsEpisode, qcAnnotationRef(), ctx, jsFact, strError);
    check(bOk, "qc 投影成功：" + strError);
    if (!bOk) {
        return;
    }
    const Json jsExpected = parse(kExpectedQc);
    checkFactBasics(jsFact, "platform_qc", "qc");
    check(jsFact["native_id"] == std::string("platform_qc/") + kIdF + "/v1/episode/0/completed",
          "qc native_id 格式");
    check(sp::canonicalJson(jsFact["subject"]) == sp::canonicalJson(jsExpected["subject"]),
          "qc subject 与向量一致");
    check(sp::canonicalJson(jsFact["source_ref"]) ==
              sp::canonicalJson(jsExpected["source_ref"]),
          "qc source_ref 与向量一致");
    check(sp::canonicalJson(jsFact["source"]) == sp::canonicalJson(jsExpected["source"]),
          "qc source 与向量一致");
    check(jsFact["native_ref"].is_null(), "qc native_ref 为 null");
    check(jsFact["links"].size() == 1, "qc 只有一条 checked_by");
    checkLink(jsFact, 0, "checked_by", annotationRefJson(kIdE, 6, 0, kAnnotationSha),
              qcRefJson(kIdF, 1, 0, kQcDigest), emptyRoles(), "qc");
    check(jsFact["gaps"].empty(), "qc 无 gap");
    checkEquals(jsFact, jsExpected, "qc");
    checkIdentity(jsFact, "platform_qc", kQcRecordSha, kQcEvidenceId, kQcNodeId, "qc");

    // 主体摘要取完整单集对象，不取索引汇总行或 decision 子对象。
    const std::string strFullDigest = sp::sha256Hex(sp::canonicalJson(jsEpisode));
    check(jsFact["subject"]["digest"] == strFullDigest, "qc 主体摘要为完整单集对象 JCS 摘要");
    check(jsFact["subject"]["digest"] !=
              sp::sha256Hex(sp::canonicalJson(jsIndex["episodes"][0])),
          "qc 主体摘要不是索引汇总行摘要");
    check(jsFact["subject"]["digest"] !=
              sp::sha256Hex(sp::canonicalJson(Json{{"decision", "REVIEW"}})),
          "qc 主体摘要不是 decision 子对象摘要");
    check(jsFact["source"]["sha256"] == kQcFileSha, "qc 源摘要为单集文件字节摘要");
    check(jsFact["subject"]["digest"] != jsFact["source"]["sha256"],
          "qc 主体摘要与源字节摘要分开保存");

    // 单集对象任一字段变化都会改变主体摘要。
    Json jsChanged = jsEpisode;
    jsChanged["decision"] = "PASS";
    Json jsChangedFact;
    check(projectPlatformQc(jsIndex, jsChanged, qcAnnotationRef(), ctx, jsChangedFact, strError),
          "qc 变换单集对象仍可投影：" + strError);
    check(jsChangedFact["subject"]["digest"] ==
              sp::sha256Hex(sp::canonicalJson(jsChanged)),
          "qc 主体摘要随完整对象变化");
    check(jsChangedFact["subject"]["digest"] != jsFact["subject"]["digest"],
          "qc 结论变化改变主体摘要");

    // 被检标注摘要不一致：不建 checked_by。
    Json jsBadAnnotation = qcAnnotationRef();
    jsBadAnnotation["annotation_digest"] = kDigF;
    Json jsBadAnnotationFact;
    check(projectPlatformQc(jsIndex, jsEpisode, jsBadAnnotation, ctx, jsBadAnnotationFact,
                            strError),
          "qc 标注摘要不一致仍可投影：" + strError);
    check(jsBadAnnotationFact["links"].empty(), "qc 标注摘要不一致不建 checked_by");
    checkGap(jsBadAnnotationFact, "annotation_ref.digest", "DIGEST_MISMATCH",
             "qc 标注摘要不一致");

    // 缺被检标注引用：只登记 gap，不猜测任意标注。
    Json jsNoAnnotationFact;
    check(projectPlatformQc(jsIndex, jsEpisode, Json(), ctx, jsNoAnnotationFact, strError),
          "qc 缺标注引用仍可投影：" + strError);
    check(jsNoAnnotationFact["links"].empty(), "qc 缺标注引用不建 checked_by");
    checkGap(jsNoAnnotationFact, "annotation_ref", "REFERENCE_MISSING", "qc 缺标注引用");

    // 被检标注集不一致：不建 checked_by。
    const Json jsOtherIndexRef = annotationRefJson(kIdE, 6, 1, kAnnotationSha);
    Json jsOtherIndexFact;
    check(projectPlatformQc(jsIndex, jsEpisode, jsOtherIndexRef, ctx, jsOtherIndexFact,
                            strError),
          "qc 标注集不一致仍可投影：" + strError);
    check(jsOtherIndexFact["links"].empty(), "qc 标注集不一致不建 checked_by");
    checkGap(jsOtherIndexFact, "annotation_ref.episode_index", "VALUE_MISMATCH",
             "qc 标注集不一致");

    // 缺单集文件字节摘要：拒绝，不伪造 source。
    AdapterContext ctxNoSource = ctx;
    ctxNoSource.m_jsSourceSha256.erase("qc/episodes/000000.json");
    Json jsIgnored;
    check(!projectPlatformQc(jsIndex, jsEpisode, qcAnnotationRef(), ctxNoSource, jsIgnored,
                             strError),
          "qc 缺单集文件字节摘要被拒绝");

    // 结果包固定身份也可直接作为索引输入，不依赖索引汇总行。
    const Json jsResultOnly = Json{{"package_id", kIdF},
                                   {"version", 1},
                                   {"manifest_digest", kDig6}};
    Json jsResultOnlyFact;
    check(projectPlatformQc(jsResultOnly, jsEpisode, qcAnnotationRef(), ctx, jsResultOnlyFact,
                            strError),
          "qc 结果包固定身份可直接投影：" + strError);
    check(sp::canonicalJson(jsResultOnlyFact) == sp::canonicalJson(jsFact),
          "qc 结果包固定身份与索引输入得到同一事实");

    // 只有被检来源包、没有结果包固定身份的索引必须拒绝。
    Json jsIndexSourceOnly = jsIndex;
    jsIndexSourceOnly.erase("result_ref");
    check(!projectPlatformQc(jsIndexSourceOnly, jsEpisode, qcAnnotationRef(), ctx, jsIgnored,
                             strError),
          "qc 索引只有被检来源包被拒绝");
}

void testPlatformQcSchema2Identity() {
    const AdapterContext ctx = baseContext();
    const Json jsIndex = parse(kQcIndex);
    const Json jsV2 = Json{
        {"schema_version", 2},
        {"mode", "annotated_multimodal_v1"},
        {"identity", Json{{"project_id", kProjectId},
                           {"package_id", kIdE},
                           {"episode_index", 0}}},
        {"inputs", Json{{"annotation", Json{{"version", 6},
                                             {"digest", kAnnotationSha}}}}},
        {"configuration", Json{{"mode", "annotated_multimodal_v1"}}},
        {"execution", Json{{"status", "completed"}}},
        {"coverage", Json::array()},
        {"decision", "REVIEW"},
        {"issues", Json::array()},
    };
    const std::string strBefore = sp::canonicalJson(jsV2);
    Json jsFact;
    std::string strError;
    check(projectPlatformQc(jsIndex, jsV2, qcAnnotationRef(), ctx, jsFact, strError),
          "schema2 仅 identity.episode_index 可投影：" + strError);
    check(sp::canonicalJson(jsV2) == strBefore, "schema2 源对象未被适配器修改");
    check(jsFact["native_id"] ==
              std::string("platform_qc/") + kIdF + "/v1/episode/0/completed",
          "schema2 嵌套集号进入 native_id");
    check(jsFact["subject"]["episode_index"].get<uint64_t>() == 0,
          "schema2 嵌套集号进入 subject");
    check(jsFact["subject"]["digest"] == sp::sha256Hex(sp::canonicalJson(jsV2)),
          "schema2 主体摘要仍为完整对象 JCS 摘要");
    check(jsFact["source"]["path"] == "qc/episodes/000000.json",
          "schema2 源路径按嵌套集号固定");
    check(jsFact["source"]["sha256"] == kQcFileSha,
          "schema2 源摘要保持单集文件字节摘要");
    // schema2 的 inputs.annotation.digest 必须能建立 checked_by，而不是退化为无链接。
    const std::string strV2Digest = sp::sha256Hex(sp::canonicalJson(jsV2));
    check(jsFact["links"].size() == 1, "schema2 有且仅有一条 checked_by");
    checkLink(jsFact, 0, "checked_by", annotationRefJson(kIdE, 6, 0, kAnnotationSha),
              qcRefJson(kIdF, 1, 0, strV2Digest.c_str()), emptyRoles(), "qc");
    check(jsFact["gaps"].empty(), "schema2 正常摘要无 gap");
}

void testPlatformQcSchema2Digest() {
    const AdapterContext ctx = baseContext();
    const Json jsIndex = parse(kQcIndex);
    Json jsV2 = Json{
        {"schema_version", 2},
        {"mode", "annotated_multimodal_v1"},
        {"identity", Json{{"project_id", kProjectId},
                           {"package_id", kIdE},
                           {"episode_index", 0}}},
        {"inputs", Json{{"annotation", Json{{"version", 6},
                                             {"digest", kAnnotationSha}}}}},
        {"configuration", Json{{"mode", "annotated_multimodal_v1"}}},
        {"execution", Json{{"status", "completed"}}},
        {"coverage", Json::array()},
        {"decision", "REVIEW"},
        {"issues", Json::array()},
    };
    Json jsFact;
    std::string strError;

    // 顶层 annotation_digest 与 schema2 inputs.annotation.digest 冲突：fail closed。
    Json jsDualConflict = jsV2;
    jsDualConflict["annotation_digest"] = kDigF;
    check(projectPlatformQc(jsIndex, jsDualConflict, qcAnnotationRef(), ctx, jsFact, strError),
          "schema2 双字段冲突仍可投影：" + strError);
    check(jsFact["links"].empty(), "schema2 双字段冲突不建 checked_by");
    checkGap(jsFact, "annotation_ref.digest", "DIGEST_MISMATCH",
             "schema2 双字段冲突 gap");

    // inputs.annotation.digest 与被检标注引用摘要不一致：同样 fail closed。
    Json jsRefMismatch = jsV2;
    jsRefMismatch["inputs"]["annotation"]["digest"] = kDigF;
    check(projectPlatformQc(jsIndex, jsRefMismatch, qcAnnotationRef(), ctx, jsFact, strError),
          "schema2 标注引用摘要不一致仍可投影：" + strError);
    check(jsFact["links"].empty(), "schema2 标注引用摘要不一致不建 checked_by");
    checkGap(jsFact, "annotation_ref.digest", "DIGEST_MISMATCH",
             "schema2 标注引用摘要不一致 gap");

    // inputs.annotation.digest 缺失：只登记 gap，不退化为顶层猜测。
    Json jsMissing = jsV2;
    jsMissing["inputs"]["annotation"].erase("digest");
    jsMissing["annotation_digest"] = kAnnotationSha;
    check(projectPlatformQc(jsIndex, jsMissing, qcAnnotationRef(), ctx, jsFact, strError),
          "schema2 缺 inputs 摘要仍可投影：" + strError);
    check(jsFact["links"].empty(), "schema2 缺 inputs 摘要不建 checked_by");
    checkGap(jsFact, "annotation_ref", "REFERENCE_MISSING",
             "schema2 缺 inputs 摘要 gap");
}

void testPlatformQcLegacyTopLevel() {
    const AdapterContext ctx = baseContext();
    const Json jsIndex = parse(kQcIndex);
    const Json jsEpisode = parse(kQcEpisode);
    check(jsEpisode["schema_version"] == 1, "旧 QC 向量为 schema1");
    check(jsEpisode.contains("episode_index"), "旧 QC 向量使用顶层 episode_index");
    Json jsFact;
    std::string strError;
    check(projectPlatformQc(jsIndex, jsEpisode, qcAnnotationRef(), ctx, jsFact, strError),
          "schema1 顶层 episode_index 仍可投影：" + strError);
    check(jsFact["native_id"] ==
              std::string("platform_qc/") + kIdF + "/v1/episode/0/completed",
          "schema1 顶层集号进入 native_id");
    check(jsFact["subject"]["episode_index"].get<uint64_t>() == 0,
          "schema1 顶层集号进入 subject");
}

void testPlatformQcIdentityConflict() {
    const AdapterContext ctx = baseContext();
    const Json jsIndex = parse(kQcIndex);
    Json jsSchema2 = Json{
        {"schema_version", 2},
        {"identity", Json{{"episode_index", 0}}},
        {"episode_index", 1},
    };
    Json jsFact;
    std::string strError;
    check(!projectPlatformQc(jsIndex, jsSchema2, qcAnnotationRef(), ctx, jsFact, strError),
          "schema2 顶层与 identity 集号冲突被拒绝");
    check(strError.find("冲突") != std::string::npos,
          "schema2 冲突错误说明冲突");

    Json jsLegacy = parse(kQcEpisode);
    jsLegacy["identity"] = Json{{"episode_index", 1}};
    check(!projectPlatformQc(jsIndex, jsLegacy, qcAnnotationRef(), ctx, jsFact, strError),
          "schema1 顶层与 identity 集号冲突被拒绝");
    check(strError.find("冲突") != std::string::npos,
          "schema1 冲突错误说明冲突");
}

// ---------------------------------------------------------------------------
// platform_review
// ---------------------------------------------------------------------------

void testPlatformReview() {
    const AdapterContext ctx = baseContext();
    const Json jsBody = parse(kReviewBody);
    Json jsFact;
    std::string strError;
    const bool bOk = projectPlatformReview(jsBody, ctx, jsFact, strError);
    check(bOk, "review 投影成功：" + strError);
    if (!bOk) {
        return;
    }
    const Json jsExpected = parse(kExpectedReview);
    checkFactBasics(jsFact, "platform_review", "review");
    check(jsFact["native_id"] == std::string("platform_review/") + kReviewId + "/seq1",
          "review native_id 格式");
    check(sp::canonicalJson(jsFact["subject"]) == sp::canonicalJson(jsExpected["subject"]),
          "review subject 与向量一致");
    check(sp::canonicalJson(jsFact["native_ref"]) ==
              sp::canonicalJson(jsExpected["native_ref"]),
          "review native_ref 与向量一致");
    check(sp::canonicalJson(jsFact["source"]) == sp::canonicalJson(jsExpected["source"]),
          "review source 与向量一致");
    check(jsFact["source"]["sha256"] == kReviewSha, "review 源摘要为正文副本摘要");
    check(jsFact["source_ref"].is_null(), "review source_ref 为 null");
    check(jsFact["links"].size() == 1, "review 只有一条 reviewed_by");
    checkLink(jsFact, 0, "reviewed_by", qcRefJson(kIdF, 1, 0, kQcDigest),
              Json{{"kind", "review"}, {"id", kReviewId}}, emptyRoles(), "review");
    check(jsFact["gaps"].empty(), "review 无 gap");
    checkEquals(jsFact, jsExpected, "review");
    checkIdentity(jsFact, "platform_review", kReviewRecordSha, kReviewEvidenceId, kReviewNodeId,
                  "review");
    check(jsFact["native_ref"]["sha256"] == sp::sha256Hex(sp::canonicalJson(jsBody) + "\n"),
          "review 正文副本为 JCS+LF 摘要");

    // 缺 qc_ref：只建占位 gap，不按当前 QC 回填。
    Json jsNoQc = jsBody;
    jsNoQc.erase("qc_ref");
    Json jsNoQcFact;
    check(projectPlatformReview(jsNoQc, ctx, jsNoQcFact, strError),
          "review 缺 qc_ref 仍可投影：" + strError);
    check(jsNoQcFact["links"].empty(), "review 缺 qc_ref 不建 reviewed_by");
    checkGap(jsNoQcFact, "qc_ref", "REFERENCE_MISSING", "review 缺 qc_ref");

    // QC 摘要未冻结：不猜测 QC 实体摘要。
    AdapterContext ctxNoRefs = ctx;
    ctxNoRefs.m_jsEvidenceRefs = Json::object();
    Json jsNoDigestFact;
    check(projectPlatformReview(jsBody, ctxNoRefs, jsNoDigestFact, strError),
          "review 缺 QC 摘要仍可投影：" + strError);
    check(jsNoDigestFact["links"].empty(), "review 缺 QC 摘要不建 reviewed_by");
    checkGap(jsNoDigestFact, "qc_ref.digest", "REFERENCE_MISSING", "review 缺 QC 摘要");

    // qc_ref 集与正文集不一致。
    Json jsMismatch = jsBody;
    jsMismatch["qc_ref"]["episode_index"] = 1;
    Json jsMismatchFact;
    check(projectPlatformReview(jsMismatch, ctx, jsMismatchFact, strError),
          "review qc_ref 集不一致仍可投影：" + strError);
    check(jsMismatchFact["links"].empty(), "review qc_ref 集不一致不建 reviewed_by");
    checkGap(jsMismatchFact, "qc_ref.episode_index", "VALUE_MISMATCH",
             "review qc_ref 集不一致");

    // 缺固定身份字段：拒绝。
    Json jsNoSeq = jsBody;
    jsNoSeq.erase("review_seq");
    Json jsIgnored;
    check(!projectPlatformReview(jsNoSeq, ctx, jsIgnored, strError),
          "review 缺 review_seq 被拒绝");

    // 超长 review_id 改用完整身份摘要，仍满足 business_id 上限。
    Json jsLong = jsBody;
    jsLong["review_id"] = longReviewId();
    Json jsLongFact;
    check(projectPlatformReview(jsLong, ctx, jsLongFact, strError),
          "review 超长 review_id 可投影：" + strError);
    const std::string strLongId = jsLongFact["native_id"].get<std::string>();
    check(strLongId.size() <= 256, "review 超长身份 native_id 不超过 256 字节");
    const Json jsLongIdentity = Json{{"review_id", longReviewId().get<std::string>()},
                                     {"review_seq", 1}};
    check(strLongId == std::string("platform_review/") +
                            sp::sha256Hex(sp::canonicalJson(jsLongIdentity)),
          "review 超长身份使用完整身份摘要");
    Json jsLongSeq = jsLong;
    jsLongSeq["review_seq"] = 2;
    Json jsLongSeqFact;
    check(projectPlatformReview(jsLongSeq, ctx, jsLongSeqFact, strError),
          "review 超长身份不同修订可投影：" + strError);
    check(jsLongSeqFact["native_id"] != jsLongFact["native_id"],
          "review 超长身份的 native_id 含业务修订，不跨修订碰撞");
}

// ---------------------------------------------------------------------------
// platform_snapshot
// ---------------------------------------------------------------------------

void checkSnapshotLinks(const Json &jsFact) {
    const Json jsSnapshotRef = Json{{"kind", "snapshot"},
                                    {"id", "snapshot-native-adapters-001"},
                                    {"digest", kSnapshotSha}};
    checkLink(jsFact, 0, "snapshot_contains", jsSnapshotRef,
              derivedRefJson(kIdE, 6, 0, kDig5), emptyRoles(), "snapshot");
    checkLink(jsFact, 1, "snapshot_uses_evidence", jsSnapshotRef,
              annotationRefJson(kIdE, 6, 0, kAnnotationSha), admissionRoles(), "snapshot");
    checkLink(jsFact, 2, "snapshot_uses_evidence", jsSnapshotRef,
              qcRefJson(kIdF, 1, 0, kQcDigest), admissionRoles(), "snapshot");
    checkLink(jsFact, 3, "snapshot_uses_evidence", jsSnapshotRef,
              Json{{"kind", "review"}, {"id", kReviewId}}, admissionRoles(), "snapshot");
}

void testPlatformSnapshot() {
    const AdapterContext ctx = baseContext();
    const Json jsSnapshot = parse(kSnapshot);
    const Json jsSplits = parse(kSplits);
    Json jsFact;
    std::string strError;
    const bool bOk = projectPlatformSnapshot(jsSnapshot, jsSplits, ctx, jsFact, strError);
    check(bOk, "snapshot 投影成功：" + strError);
    if (!bOk) {
        return;
    }
    const Json jsExpected = parse(kExpectedSnapshot);
    checkFactBasics(jsFact, "platform_snapshot", "snapshot");
    check(jsFact["native_id"] == "platform_snapshot/snapshot-native-adapters-001/frozen",
          "snapshot native_id 格式");
    check(sp::canonicalJson(jsFact["subject"]) == sp::canonicalJson(jsExpected["subject"]),
          "snapshot subject 与向量一致");
    check(sp::canonicalJson(jsFact["native_ref"]) ==
              sp::canonicalJson(jsExpected["native_ref"]),
          "snapshot native_ref 与向量一致");
    check(sp::canonicalJson(jsFact["source"]) == sp::canonicalJson(jsExpected["source"]),
          "snapshot source 与向量一致");
    check(jsFact["source_ref"].is_null(), "snapshot source_ref 为 null");
    check(jsFact["links"].size() == 4, "snapshot 有四条关系");
    checkSnapshotLinks(jsFact);
    check(jsFact["gaps"].empty(), "snapshot 无 gap");
    checkEquals(jsFact, jsExpected, "snapshot");
    checkIdentity(jsFact, "platform_snapshot", kSnapshotRecordSha, kSnapshotEvidenceId,
                  kSnapshotNodeId, "snapshot");
    check(jsFact["subject"]["digest"] == kSnapshotSha, "snapshot 主体摘要为导出文件字节摘要");
    check(jsFact["native_ref"]["sha256"] == jsFact["source"]["sha256"],
          "snapshot 源与原生引用同摘要");

    // 成员证据缺失：只登记 gap，不建立成员或证据边。
    AdapterContext ctxNoEvidence = ctx;
    ctxNoEvidence.m_jsSnapshotEvidence = Json::object();
    Json jsNoEvidence;
    check(projectPlatformSnapshot(jsSnapshot, jsSplits, ctxNoEvidence, jsNoEvidence, strError),
          "snapshot 缺证据正文仍可投影：" + strError);
    check(jsNoEvidence["links"].empty(), "snapshot 缺证据正文无成员边");
    checkGap(jsNoEvidence, "episodes[0].evidence_file", "REFERENCE_MISSING",
             "snapshot 缺证据正文");

    // 证据文件字节与冻结清单不一致：不投影该成员。
    AdapterContext ctxBadEvidence = ctx;
    ctxBadEvidence.m_jsSourceSha256["evidence/episode-000000.json"] = kDigF;
    Json jsBadEvidence;
    check(projectPlatformSnapshot(jsSnapshot, jsSplits, ctxBadEvidence, jsBadEvidence, strError),
          "snapshot 证据摘要不一致仍可投影：" + strError);
    check(jsBadEvidence["links"].empty(), "snapshot 证据摘要不一致无成员边");
    checkGap(jsBadEvidence, "episodes[0].evidence_sha256", "DIGEST_MISMATCH",
             "snapshot 证据摘要不一致");

    // 成员未映射到固定 split。
    Json jsNoSplit = jsSplits;
    jsNoSplit["train"] = Json::array();
    Json jsNoSplitFact;
    check(projectPlatformSnapshot(jsSnapshot, jsNoSplit, ctx, jsNoSplitFact, strError),
          "snapshot 缺 split 仍可投影：" + strError);
    check(jsNoSplitFact["links"].size() == 4, "snapshot 缺 split 不影响成员边");
    checkGap(jsNoSplitFact, "episodes[0].split", "REFERENCE_MISSING", "snapshot 缺 split");

    // 成员出现在多个 split：不重新划分。
    Json jsAmbiguousSplit = jsSplits;
    jsAmbiguousSplit["val"] = Json::array({kEpisodeId});
    Json jsAmbiguousSplitFact;
    check(projectPlatformSnapshot(jsSnapshot, jsAmbiguousSplit, ctx, jsAmbiguousSplitFact,
                                  strError),
          "snapshot 歧义 split 仍可投影：" + strError);
    checkGap(jsAmbiguousSplitFact, "episodes[0].split", "AMBIGUOUS_REFERENCE",
             "snapshot 歧义 split");

    // splits 与 snapshot 身份不一致。
    Json jsWrongSplitsId = jsSplits;
    jsWrongSplitsId["snapshot_id"] = "snapshot-other";
    Json jsWrongSplitsIdFact;
    check(projectPlatformSnapshot(jsSnapshot, jsWrongSplitsId, ctx, jsWrongSplitsIdFact,
                                  strError),
          "snapshot splits 身份不一致仍可投影：" + strError);
    checkGap(jsWrongSplitsIdFact, "splits.snapshot_id", "VALUE_MISMATCH",
             "snapshot splits 身份不一致");

    // splits 文件字节摘要不一致。
    AdapterContext ctxBadSplits = ctx;
    ctxBadSplits.m_jsSourceSha256["splits.json"] = kDigF;
    Json jsBadSplits;
    check(projectPlatformSnapshot(jsSnapshot, jsSplits, ctxBadSplits, jsBadSplits, strError),
          "snapshot splits 摘要不一致仍可投影：" + strError);
    checkGap(jsBadSplits, "splits_sha256", "DIGEST_MISMATCH", "snapshot splits 摘要不一致");

    // 缺固定 splits：只登记 gap。
    Json jsMissingSplits;
    check(projectPlatformSnapshot(jsSnapshot, Json(), ctx, jsMissingSplits, strError),
          "snapshot 缺 splits 仍可投影：" + strError);
    checkGap(jsMissingSplits, "splits", "REFERENCE_MISSING", "snapshot 缺 splits");

    // QC 实体摘要未冻结：其余证据边保留，只缺 QC 边。
    AdapterContext ctxNoQcRef = ctx;
    ctxNoQcRef.m_jsEvidenceRefs.erase("qc/ffffffffffffffffffffffffffffffff/v1/episode/0");
    Json jsNoQcFact;
    check(projectPlatformSnapshot(jsSnapshot, jsSplits, ctxNoQcRef, jsNoQcFact, strError),
          "snapshot 缺 QC 摘要仍可投影：" + strError);
    check(jsNoQcFact["links"].size() == 3, "snapshot 缺 QC 摘要保留其余三条边");
    checkGap(jsNoQcFact, "episodes[0].qc.digest", "REFERENCE_MISSING",
             "snapshot 缺 QC 摘要");

    // 成员 episode_id 与证据正文不一致。
    Json jsMemberMismatch = jsSnapshot;
    jsMemberMismatch["episodes"][0]["episode_id"] = "episode/other";
    Json jsMemberMismatchFact;
    check(projectPlatformSnapshot(jsMemberMismatch, jsSplits, ctx, jsMemberMismatchFact,
                                  strError),
          "snapshot 成员集不一致仍可投影：" + strError);
    checkGap(jsMemberMismatchFact, "episodes[0].episode_id", "VALUE_MISMATCH",
             "snapshot 成员集不一致");

    // 按证据文件分组的已冻结引用同样可用。
    AdapterContext ctxBucket = baseContext();
    ctxBucket.m_jsEvidenceRefs = Json::object();
    ctxBucket.m_jsEvidenceRefs["evidence/episode-000000.json"] =
        Json{{"annotation", annotationRefJson(kIdE, 6, 0, kAnnotationSha)},
             {"qc", qcRefJson(kIdF, 1, 0, kQcDigest)}};
    Json jsBucketFact;
    check(projectPlatformSnapshot(jsSnapshot, jsSplits, ctxBucket, jsBucketFact, strError),
          "snapshot 分组证据引用可投影：" + strError);
    check(jsBucketFact["links"].size() == 4, "snapshot 分组证据引用建四条边");
    check(jsBucketFact["gaps"].empty(), "snapshot 分组证据引用无 gap");

    // 证据内标注集与成员集不一致：不把该标注挂到成员。
    AdapterContext ctxAnnotationIndex = ctx;
    Json jsOtherEvidence = parse(kEvidence);
    jsOtherEvidence["annotation"]["episode_index"] = 1;
    ctxAnnotationIndex.m_jsSnapshotEvidence["evidence/episode-000000.json"] =
        jsOtherEvidence;
    Json jsAnnotationIndexFact;
    check(projectPlatformSnapshot(jsSnapshot, jsSplits, ctxAnnotationIndex,
                                  jsAnnotationIndexFact, strError),
          "snapshot 标注集不一致仍可投影：" + strError);
    check(jsAnnotationIndexFact["links"].size() == 3, "snapshot 标注集不一致少一条标注边");
    checkGap(jsAnnotationIndexFact, "episodes[0].annotation.episode_index", "VALUE_MISMATCH",
             "snapshot 标注集不一致");

    // 证据内审核集与成员集不一致：不把该审核挂到成员。
    AdapterContext ctxReviewIndex = ctx;
    Json jsOtherReviewEvidence = parse(kEvidence);
    jsOtherReviewEvidence["review"]["episode_index"] = 1;
    ctxReviewIndex.m_jsSnapshotEvidence["evidence/episode-000000.json"] =
        jsOtherReviewEvidence;
    Json jsReviewIndexFact;
    check(projectPlatformSnapshot(jsSnapshot, jsSplits, ctxReviewIndex, jsReviewIndexFact,
                                  strError),
          "snapshot 审核集不一致仍可投影：" + strError);
    check(jsReviewIndexFact["links"].size() == 3, "snapshot 审核集不一致少一条审核边");
    checkGap(jsReviewIndexFact, "episodes[0].review.episode_index", "VALUE_MISMATCH",
             "snapshot 审核集不一致");

    // 证据摘要字段非法：按无效负载处理，不投影成员。
    Json jsBadEvidenceField = jsSnapshot;
    jsBadEvidenceField["episodes"][0]["evidence_sha256"] = "not-a-sha256";
    Json jsBadEvidenceFieldFact;
    check(projectPlatformSnapshot(jsBadEvidenceField, jsSplits, ctx, jsBadEvidenceFieldFact,
                                  strError),
          "snapshot 证据摘要字段非法仍可投影：" + strError);
    check(jsBadEvidenceFieldFact["links"].empty(),
          "snapshot 证据摘要字段非法无成员边");
    checkGap(jsBadEvidenceFieldFact, "episodes[0].evidence_sha256", "INVALID_PAYLOAD",
             "snapshot 证据摘要字段非法");

    // 快照与证据都没有 episode_id：无法映射固定 split。
    AdapterContext ctxNoEpisodeId = ctx;
    Json jsNoEpisodeIdEvidence = parse(kEvidence);
    jsNoEpisodeIdEvidence.erase("episode_id");
    ctxNoEpisodeId.m_jsSnapshotEvidence["evidence/episode-000000.json"] =
        jsNoEpisodeIdEvidence;
    Json jsNoEpisodeIdSnapshot = jsSnapshot;
    jsNoEpisodeIdSnapshot["episodes"][0].erase("episode_id");
    Json jsNoEpisodeIdFact;
    check(projectPlatformSnapshot(jsNoEpisodeIdSnapshot, jsSplits, ctxNoEpisodeId,
                                  jsNoEpisodeIdFact, strError),
          "snapshot 缺 episode_id 仍可投影：" + strError);
    checkGap(jsNoEpisodeIdFact, "episodes[0].episode_id", "REFERENCE_MISSING",
             "snapshot 缺 episode_id");
}

// ---------------------------------------------------------------------------
// 共享不变量
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// 线上反馈原始包桥接与转换报告来源补齐
// ---------------------------------------------------------------------------

void testOnlineFeedbackPackageContext() {
    const std::string strProject(32, '1');
    const std::string strOtherProject(32, '2');
    const std::string strRawSha(64, 'a');
    Json jsManifest = parse(kManifest);
    jsManifest["metadata"]["tags"] = {
        {"online_feedback_episode_id", "robot_007/batch-20261014-001/attempt-000003"},
        {"online_feedback_raw_sha256", strRawSha}};
    BlobFact blob{strProject, strRawSha, true};
    const BlobFactLookup lookup = [&blob](const std::string &strBlobId, BlobFact &out) {
        if (strBlobId != "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa") {
            return false;
        }
        out = blob;
        return true;
    };

    AdapterContext ctx;
    OnlineFeedbackSource source;
    std::string strError;
    OnlineFeedbackStatus status =
        resolveOnlineFeedbackPackageContext(strProject, jsManifest, lookup, ctx, source, strError);
    check(status == OnlineFeedbackStatus::kResolved,
          "线上反馈用例：标签、Manifest 与 Blob 一致时解析成功：" + strError);
    check(source.m_strEpisodeId == "robot_007/batch-20261014-001/attempt-000003",
          "线上反馈用例：episode_id 来自标签而非文件名");
    check(source.m_strPath == "raw/episode.hdf5", "线上反馈用例：保留原始相对路径");
    check(source.m_strSha256 == strRawSha, "线上反馈用例：摘要来自实际 Blob");
    check(ctx.m_jsEpisodeMap.is_array() && ctx.m_jsEpisodeMap.size() == 1,
          "线上反馈用例：只生成一个入库映射");

    Json jsFact;
    check(projectPlatformPackage(packageMeta(), jsManifest, ctx, jsFact, strError),
          "线上反馈用例：包事实可投影：" + strError);
    bool bStoredAs = false;
    for (const Json &jsLink : jsFact["links"]) {
        if (jsLink.value("type", "") == "stored_as") {
            bStoredAs = true;
        }
    }
    check(bStoredAs, "线上反馈用例：建立 stored_as");

    // 辅助文件即使声明与 raw 相同的摘要，也不因摘要回退被误判为已入库。
    Json jsWithAux = jsManifest;
    jsWithAux["entries"].push_back(
        Json{{"path", "metadata/attempt-000003.json"},
             {"role", "auxiliary"},
             {"blob_id", "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"},
             {"sha256", strRawSha}});
    jsWithAux["entries"].push_back(
        Json{{"path", "logs/no-role.json"},
             {"blob_id", "cccccccccccccccccccccccccccccccc"},
             {"sha256", strRawSha}});
    AdapterContext ctxAux;
    status = resolveOnlineFeedbackPackageContext(strProject, jsWithAux, lookup, ctxAux, source,
                                                 strError);
    check(status == OnlineFeedbackStatus::kResolved, "线上反馈用例：含辅助文件仍可解析");
    Json jsAuxFact;
    check(projectPlatformPackage(packageMeta(), jsWithAux, ctxAux, jsAuxFact, strError),
          "线上反馈用例：含辅助文件的包可投影：" + strError);
    bool bAuxGap = false;
    bool bNoRoleGap = false;
    for (const Json &jsGap : jsAuxFact["gaps"]) {
        if (jsGap.value("field", "") == "entries[1].episode_id") {
            bAuxGap = true;
        }
        if (jsGap.value("field", "") == "entries[2].episode_id") {
            bNoRoleGap = true;
        }
    }
    check(bAuxGap && bNoRoleGap,
          "线上反馈用例：辅助/无角色文件不生成 stored_as，只登记缺口");

    // 标签摘要与 Blob 实际摘要不一致：不建立映射。
    Json jsWrongTag = jsManifest;
    jsWrongTag["metadata"]["tags"]["online_feedback_raw_sha256"] = std::string(64, 'b');
    AdapterContext ctxWrong;
    status = resolveOnlineFeedbackPackageContext(strProject, jsWrongTag, lookup, ctxWrong, source,
                                                 strError);
    check(status == OnlineFeedbackStatus::kInvalid, "线上反馈用例：标签摘要不符判为无效");
    check(ctxWrong.m_jsEpisodeMap.is_object() && ctxWrong.m_jsEpisodeMap.empty(),
          "线上反馈用例：无效包不产生映射");

    // Blob 属于其他项目：即使摘要一致也拒绝。
    BlobFact otherBlob{strOtherProject, strRawSha, true};
    const BlobFactLookup crossProjectLookup =
        [&otherBlob](const std::string &strBlobId, BlobFact &out) {
            if (strBlobId != "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa") {
                return false;
            }
            out = otherBlob;
            return true;
        };
    AdapterContext ctxCross;
    status = resolveOnlineFeedbackPackageContext(strProject, jsManifest, crossProjectLookup,
                                                 ctxCross, source, strError);
    check(status == OnlineFeedbackStatus::kInvalid, "线上反馈用例：跨项目 Blob 判为无效");
    check(ctxCross.m_jsEpisodeMap.empty(), "线上反馈用例：跨项目包不产生映射");

    // 未携带标签的普通包：不从路径/role 推断，也不产生 stored_as。
    Json jsUntagged = parse(kManifest);
    AdapterContext ctxOrdinary;
    status = resolveOnlineFeedbackPackageContext(strProject, jsUntagged, lookup, ctxOrdinary,
                                                 source, strError);
    check(status == OnlineFeedbackStatus::kOrdinary, "线上反馈用例：未打标签判为普通包");
    check(ctxOrdinary.m_jsEpisodeMap.empty(), "线上反馈用例：普通包不产生映射");
    Json jsOrdinaryFact;
    check(projectPlatformPackage(packageMeta(), jsUntagged, ctxOrdinary, jsOrdinaryFact, strError),
          "线上反馈用例：普通包仍可投影");
    bool bOrdinaryStoredAs = false;
    for (const Json &jsLink : jsOrdinaryFact["links"]) {
        if (jsLink.value("type", "") == "stored_as") {
            bOrdinaryStoredAs = true;
        }
    }
    check(!bOrdinaryStoredAs, "线上反馈用例：未打标签的 HDF5 不生成 stored_as");

    // 多 raw / 非 HDF5 raw / 半套标签都判为无效。
    Json jsTwoRaw = jsManifest;
    Json jsSecond = jsManifest["entries"][0];
    jsSecond["path"] = "raw/episode_2.hdf5";
    jsTwoRaw["entries"].push_back(jsSecond);
    AdapterContext ctxTwoRaw;
    status = resolveOnlineFeedbackPackageContext(strProject, jsTwoRaw, lookup, ctxTwoRaw, source,
                                                 strError);
    check(status == OnlineFeedbackStatus::kInvalid, "线上反馈用例：多个 raw HDF5 判为无效");

    Json jsNonHdf5 = jsManifest;
    jsNonHdf5["entries"][0]["path"] = "raw/episode.bin";
    AdapterContext ctxNonHdf5;
    status = resolveOnlineFeedbackPackageContext(strProject, jsNonHdf5, lookup, ctxNonHdf5, source,
                                                 strError);
    check(status == OnlineFeedbackStatus::kInvalid, "线上反馈用例：非 HDF5 raw 判为无效");

    Json jsHalfTags = jsManifest;
    jsHalfTags["metadata"]["tags"].erase("online_feedback_raw_sha256");
    AdapterContext ctxHalf;
    status = resolveOnlineFeedbackPackageContext(strProject, jsHalfTags, lookup, ctxHalf, source,
                                                 strError);
    check(status == OnlineFeedbackStatus::kInvalid, "线上反馈用例：半套标签判为无效");
}

void testConversionReportSourcePreparation() {
    const std::string strRawSha(64, 'a');
    const Json jsWorkerReport = {
        {"source",
         {{"hdf5_path", "episode.hdf5"}, {"hdf5_digest", strRawSha}, {"hdf5_size", 4096}}},
        {"provenance",
         {{"hdf5_digest", strRawSha},
          {"lerobot_digest", std::string(64, 'b')},
          {"episode_map",
           Json::array({{{"path", "raw/episode.hdf5"}, {"episode_index", 0}}})}}}};
    const Json jsAuthoritative = {{"package_id", kIdD}, {"version", 1}};
    Json jsPrepared;
    std::string strError;
    check(prepareConversionReportSource(jsWorkerReport, jsAuthoritative, true, jsPrepared,
                                        strError),
          "转换报告用例：实际 Worker 形状可补齐来源：" + strError);
    check(jsPrepared["source"].value("package_id", "") == kIdD,
          "转换报告用例：补齐 package_id");
    check(jsPrepared["source"].value("version", uint64_t{0}) == 1,
          "转换报告用例：补齐 version");
    check(jsPrepared["source"].value("hdf5_digest", "") == strRawSha,
          "转换报告用例：保留原始摘要字段");
    check(!jsWorkerReport["source"].contains("package_id"),
          "转换报告用例：不改写原始报告对象");

    check(conversionReportMatchesOnlineFeedbackSource(jsPrepared, "raw/episode.hdf5", strRawSha),
          "转换报告用例：路径与摘要一致时可建立 derived_from");
    check(!conversionReportMatchesOnlineFeedbackSource(jsPrepared, "raw/other.hdf5", strRawSha),
          "转换报告用例：路径不符时不建立 derived_from");
    check(!conversionReportMatchesOnlineFeedbackSource(jsPrepared, "raw/episode.hdf5",
                                                       std::string(64, 'c')),
          "转换报告用例：摘要不符时不建立 derived_from");

    // 已声明的来源必须与权威任务一致；矛盾或半套声明都拒绝。
    Json jsContradictory = jsWorkerReport;
    jsContradictory["source"]["package_id"] = kIdE;
    jsContradictory["source"]["version"] = 1;
    check(!prepareConversionReportSource(jsContradictory, jsAuthoritative, true, jsPrepared,
                                         strError),
          "转换报告用例：矛盾 source 被拒绝");

    Json jsPartial = jsWorkerReport;
    jsPartial["source"]["package_id"] = kIdD;
    check(!prepareConversionReportSource(jsPartial, jsAuthoritative, true, jsPrepared, strError),
          "转换报告用例：半套 source 被拒绝");

    check(!prepareConversionReportSource(jsWorkerReport, jsAuthoritative, false, jsPrepared,
                                         strError),
          "转换报告用例：非 HDF5 转换缺失来源不补齐");

    // 补齐后的实际 Worker 报告可直接产出成功转换事实。
    Json jsPositive;
    check(prepareConversionReportSource(jsWorkerReport, jsAuthoritative, true, jsPositive,
                                        strError),
          "转换报告用例：重新补齐可投影副本：" + strError);
    AdapterContext ctx = baseContext();
    ctx.m_jsSourceSha256["conversion/report.json"] = sp::sha256Hex(sp::dumpJson(jsPositive));
    Json jsFact;
    check(projectPlatformConversion(jsPositive, conversionResultRef(), ctx, jsFact, strError),
          "转换报告用例：补齐后转换事实可投影：" + strError);
    check(jsFact["links"].size() == 3, "转换报告用例：保留 converted_to/derived_from/materialized_in");
}

void testSharedInvariants() {
    const AdapterContext ctx = baseContext();
    Json jsPackage;
    Json jsConversion;
    Json jsAnnotation;
    Json jsQc;
    Json jsReview;
    Json jsSnapshot;
    std::string strError;
    bool bAll = true;
    bAll = projectPlatformPackage(packageMeta(), parse(kManifest), ctx, jsPackage, strError) &&
           bAll;
    bAll = projectPlatformConversion(parse(kConversionReport), conversionResultRef(), ctx,
                                     jsConversion, strError) &&
           bAll;
    bAll = projectPlatformAnnotation(annotationSubmission(), parse(kAnnotationEntry), ctx,
                                     jsAnnotation, strError) &&
           bAll;
    bAll = projectPlatformQc(parse(kQcIndex), parse(kQcEpisode), qcAnnotationRef(), ctx, jsQc,
                             strError) &&
           bAll;
    bAll = projectPlatformReview(parse(kReviewBody), ctx, jsReview, strError) && bAll;
    bAll = projectPlatformSnapshot(parse(kSnapshot), parse(kSplits), ctx, jsSnapshot, strError) &&
           bAll;
    check(bAll, "六个适配器全部投影成功：" + strError);
    if (!bAll) {
        return;
    }

    const std::vector<std::pair<std::string, Json>> vFacts = {
        {"platform_package", jsPackage},       {"platform_conversion", jsConversion},
        {"platform_annotation", jsAnnotation}, {"platform_qc", jsQc},
        {"platform_review", jsReview},         {"platform_snapshot", jsSnapshot},
    };
    for (const auto &pairFact : vFacts) {
        const std::string &strType = pairFact.first;
        const Json &jsFact = pairFact.second;
        const std::string strNativeId = jsFact["native_id"].get<std::string>();
        check(strNativeId.rfind(strType + "/", 0) == 0,
              strType + " native_id 以 record_type 开头");
        std::vector<std::string> vAllowed;
        if (strType == "platform_package") {
            vAllowed = {"stored_as"};
        } else if (strType == "platform_conversion") {
            vAllowed = {"converted_to", "derived_from", "materialized_in"};
        } else if (strType == "platform_annotation") {
            vAllowed = {"annotated_as"};
        } else if (strType == "platform_qc") {
            vAllowed = {"checked_by"};
        } else if (strType == "platform_review") {
            vAllowed = {"reviewed_by"};
        } else {
            vAllowed = {"snapshot_contains", "snapshot_uses_evidence"};
        }
        bool bAllowedLinks = true;
        for (const Json &jsLink : jsFact["links"]) {
            const std::string strLinkType = jsLink["type"].get<std::string>();
            if (std::find(vAllowed.begin(), vAllowed.end(), strLinkType) == vAllowed.end()) {
                bAllowedLinks = false;
            }
        }
        check(bAllowedLinks, strType + " 只含该类型允许的关系");
        bool bGapsValid = true;
        for (const Json &jsGap : jsFact["gaps"]) {
            if (!jsGap["field"].is_string() || jsGap["field"].get<std::string>().empty() ||
                !jsGap["reason"].is_string() || jsGap["reason"].get<std::string>().empty()) {
                bGapsValid = false;
            }
        }
        check(bGapsValid, strType + " 所有 gap 均有字段与原因");
        std::string strValidateError;
        check(validateNativeFact(jsFact, strValidateError),
              strType + " 重复校验通过：" + strValidateError);
    }

    check(jsPackage["native_ref"]["sha256"] == kManifestSha,
          "package 原生引用摘要为 Manifest 副本摘要");
    check(jsPackage["source"]["sha256"] == jsPackage["native_ref"]["sha256"],
          "package 源摘要与原生引用一致");
    check(jsConversion["source_ref"]["manifest_digest"] == jsConversion["subject"]["digest"],
          "conversion 源引用沿结果包固定摘要");
    check(jsAnnotation["subject"]["digest"] == jsAnnotation["source"]["sha256"],
          "annotation 标注摘要即 JSONL 字节摘要");
    check(jsQc["subject"]["digest"] != jsQc["source"]["sha256"],
          "qc 主体摘要不是报告字节摘要");
    check(jsReview["native_ref"]["sha256"] == jsReview["source"]["sha256"],
          "review 源摘要与原生引用一致");
    check(jsSnapshot["subject"]["digest"] == jsSnapshot["source"]["sha256"],
          "snapshot 主体摘要为导出字节摘要");
    check(jsSnapshot["native_ref"]["sha256"] == jsSnapshot["source"]["sha256"],
          "snapshot 源摘要与原生引用一致");
    check(jsPackage["source"]["locator"]["value"].get<std::string>().empty(),
          "package 整对象定位为空 JSON Pointer");
    check(jsAnnotation["source"]["locator"]["kind"] == "jsonl_line",
          "annotation 使用 JSONL 行定位");
    check(jsQc["source"]["path"] == "qc/episodes/000000.json", "qc 源路径按集号固定");
    check(jsReview["source"]["path"] == std::string("workflow/reviews/") + kReviewId + ".json",
          "review 源路径按 review_id 固定");
    check(jsConversion["source"]["path"] == "conversion/report.json",
          "conversion 源路径固定");
    check(jsSnapshot["source"]["path"] == "snapshot.json", "snapshot 源路径固定");
    check(jsPackage["source"]["path"] == "manifest.json", "package 源路径固定");
    check(jsAnnotation["source"]["path"] == "annotation/events.jsonl",
          "annotation 源路径固定");
}

}  // namespace

int main() {
    testPlatformPackage();
    testPlatformConversion();
    testPlatformAnnotation();
    testPlatformQc();
    testPlatformQcSchema2Identity();
    testPlatformQcSchema2Digest();
    testPlatformQcLegacyTopLevel();
    testPlatformQcIdentityConflict();
    testPlatformReview();
    testPlatformSnapshot();
    testOnlineFeedbackPackageContext();
    testConversionReportSourcePreparation();
    testSharedInvariants();
    std::cout << "血缘内部适配：" << g_nChecks << " 项检查，失败 " << g_nFailures << " 项\n";
    return g_nFailures == 0 ? 0 : 1;
}
