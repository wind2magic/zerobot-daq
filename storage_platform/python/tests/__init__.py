"""测试包标记。

存在这个文件时，`from tests import ...` 解析为**本仓库**的测试包；否则 `python/tests`
只是命名空间包，会被运行环境里同名的常规包（例如 LeRobot venv 的 site-packages/tests）
抢先解析，导致 `pytest python/tests/test_qc_e2e.py` 在 venv 里无法收集。
裸导入（`import sp_server`）由 conftest.py 的 sys.path 引导保证。
"""
