# Local build log handoff (Windows / PowerShell)

This procedure is used for the AstroBot/KytyInt22 local Windows build sessions. It lets the assistant inspect complete command output from GitHub without asking the user to paste large terminal logs or upload files in chat.

## Repository and branch

- Repository: \`lukibubi123-create/KytyInt22\`
- Use the existing development branch: \`ci/linux-release/u59-windows-20261118-int22\`
- Do **not** create a log branch, worktree, or separate repository.
- Store each captured command output as a new file under \`_build_logs/\`.
- Never overwrite an earlier log. Use a timestamp and short command label in each filename.

Example:

\`\`\`text
_build_logs/
  20261221-103700-cmake-configure.log
  20261221-104200-kyty-emulator-build.log
  20261221-110500-hybrid-dll-build.log
\`\`\`

## One-time local preparation

Run from the repository root:

\`\`\`powershell
New-Item -ItemType Directory -Force .\\_build_logs | Out-Null
\`\`\`

## Capture a command

For every relevant build or diagnostic command, create a unique timestamped log and mirror output to the terminal:

\`\`\`powershell
$log = ".\\_build_logs\\$(Get-Date -Format 'yyyyMMdd-HHmmss')-kyty-emulator-build.log"

cmake --build _Build/windows --target kyty_emulator --parallel 2>&1 |
    Tee-Object -FilePath $log

$commandExitCode = $LASTEXITCODE
Write-Host "Command exit code: $commandExitCode"
\`\`\`

The command shown is an example; use the actual command and a matching descriptive filename for each step. Capture standard output and standard error (\`2>&1\`). Record the exit code immediately after the pipeline so a failed build is not mistaken for success.

## Upload the log on the same branch

After the command has finished, inspect the log for credentials, access tokens, passwords, private keys, or other secrets. Do not upload a log containing secrets; redact them first.

Then add and push only that log file:

\`\`\`powershell
git status --short
git add $log
git diff --cached --name-only
git commit -m "logs: capture kyty emulator build"
git push origin ci/linux-release/u59-windows-20261118-int22
\`\`\`

Before committing, confirm that \`git diff --cached --name-only\` lists only the new log file. Do not use \`git add .\` or \`git add -A\` for log uploads: source changes, build outputs, and unrelated files must not be included accidentally.

If the command failed, upload its log in the same way. The exit code and full output are useful diagnostic evidence. Do not rerun or discard a failed log before preserving it.

## Assistant workflow

After the user reports that the push succeeded, fetch the newly added file from the same branch using the GitHub repository connector, read the full log, and diagnose from the actual output. Do not ask the user to paste the same output again.

When proposing the next terminal operation, always provide both parts together:
1. the command with a fresh timestamped log filename and \`Tee-Object\`;
2. the corresponding upload commands for that exact \`$log\` path.

The assistant must not claim that a build succeeded unless the recorded exit code is zero and the output confirms the expected target/artifact was produced.

## Git synchronization

The assistant may also update documentation directly on this same GitHub branch. If that happens while the local checkout is behind, synchronize before pushing local commits:

\`\`\`powershell
git pull --rebase origin ci/linux-release/u59-windows-20261118-int22
\`\`\`

Do not force-push. If a rebase conflict occurs, stop and inspect it rather than guessing.

## Scope and safety

- Logs are diagnostic artifacts, not source changes.
- Keep the existing feature freeze: do not modify emulator features just to improve logging.
- Never commit build directories, binaries, caches, credentials, or environment dumps as part of this procedure.
- A log upload is a normal commit on the existing development branch; no additional branch is involved.

## CTest: parallel and serial batches

The full test suite remains enabled, including all GPU tests. Run the normal
batch with the guest-memory tests excluded:

```powershell
ctest --test-dir _Build/windows --output-on-failure --parallel 2 -LE serial-guest-memory
```

Each invocation of `virtual_memory_allocation_tests` initializes a 13.5 GiB
guest backing store. Concurrent invocations can exceed the Windows commit limit.
CTest labels these tests `serial-guest-memory`; run them separately with one
worker:

```powershell
ctest --test-dir _Build/windows --output-on-failure --parallel 1 -L serial-guest-memory
```

The serial label covers `guest_stack_exit`, `virtual_memory_allocation`,
`guest_fp_env_fibers`, `virtual_memory_allocation_lazy_backing`,
`virtual_memory_allocation_lazy_zero`,
`virtual_memory_allocation_clamp_memo_verify`,
`virtual_memory_allocation_clamp_memo_off`, and `trinity_mode`.
These tests are not removed or disabled. Running both commands executes the
full registered suite. GPU tests remain in the parallel batch unless a
reproducible conflict demonstrates that a specific GPU test also needs isolation.
