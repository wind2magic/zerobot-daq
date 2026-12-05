"""演练上传响应丢失后的状态恢复，使用真实服务而非跳过冲突。"""
from __future__ import annotations

from types import SimpleNamespace

import pytest

from sp_server import create_project, issue_token, launch_server, server_bin_or_skip, terminate
from test_repair_service_resume import _drill_module

server_bin_or_skip()


@pytest.mark.parametrize("str_lost_step", ["complete", "part"])
def test_drill_recovers_committed_upload_response(tmp_path, monkeypatch, str_lost_step):
    module = _drill_module()
    str_project = create_project("drill-resume", tmp_path)
    monkeypatch.setattr(module, "k_token", issue_token(str_project, tmp_path, b_write=True))
    proc, str_url = launch_server(tmp_path, str_log_tag=f"sp-drill-resume-{str_lost_step}")
    node = SimpleNamespace(base_url=lambda: str_url)
    try:
        fn_request = module.http_request
        fn_urlopen = module.urllib.request.urlopen
        b_lost = False
        n_part_calls = 0

        def request(str_method, str_uri, *v_args, **map_kwargs):
            nonlocal b_lost
            tp_response = fn_request(str_method, str_uri, *v_args, **map_kwargs)
            if str_lost_step == "complete" and str_uri.endswith("/complete") and not b_lost:
                assert tp_response[0] == 200
                b_lost = True
                return 503, {"error": {"code": "database_unavailable"}}
            return tp_response

        def urlopen(req, *v_args, **map_kwargs):
            nonlocal b_lost, n_part_calls
            res = fn_urlopen(req, *v_args, **map_kwargs)
            if "/parts/" in req.full_url:
                n_part_calls += 1
                if str_lost_step == "part" and not b_lost:
                    assert res.status == 200
                    res.close()
                    b_lost = True
                    raise module.urllib.error.HTTPError(req.full_url, 503, "response lost", {}, None)
            return res

        monkeypatch.setattr(module, "http_request", request)
        monkeypatch.setattr(module.urllib.request, "urlopen", urlopen)
        with pytest.raises((RuntimeError, module.urllib.error.HTTPError)):
            module.upload_small(node, "same-operation")
        js_result = module.upload_small(node, "same-operation")
        assert js_result["blob_id"]
        assert n_part_calls == 1, "状态恢复后不得重复发送已完成分片"
        assert module.upload_small(node, "same-operation") == js_result
    finally:
        terminate(proc)
