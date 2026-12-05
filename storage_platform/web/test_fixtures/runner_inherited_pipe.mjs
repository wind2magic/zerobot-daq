// 父进程退出后，孙进程仍持有 stdout/stderr；运行器的超时必须能终止整组并结算。
import { spawn } from 'node:child_process';
spawn(process.execPath, ['-e', 'setInterval(() => {}, 1000)'], { stdio: ['ignore', 1, 2] });
process.exit(0);
