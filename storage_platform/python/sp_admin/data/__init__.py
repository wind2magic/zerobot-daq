"""sp_admin 的随包数据：血缘契约固定版本（§15.1，不运行时下载）。

- ``lineage-v1.schema.json`` / ``parser-registry.json`` 是 ``docs/`` 权威副本的
  逐字节拷贝；``python/tests/test_lineage_distribution.py`` 校验一致性。
- 本文件让 ``data`` 成为普通包，``importlib.resources.files("sp_admin.data")`` 在
  Python 3.10+ 的所有后端（含 zipimport）都能解析。
- 不在此处读写业务数据；这里只放随包只读资源。
"""
