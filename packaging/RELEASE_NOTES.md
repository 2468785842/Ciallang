# Ciallang 0.1.1

Ciallang 0.1.1 是 0.1.0 的补丁版本，修复语言服务器对外部 JSON-RPC 客户端所发送
Unicode 转义的解码问题，运行时语言行为没有变化。

## 修复

- `cial-lsp` 解码 JSON 字符串中的 `\uXXXX`（包括代理对）后不再多推进一个字符。
  此前 LSP4IJ 等标准 JSON 客户端把 `=` 合法转义为 `\u003d` 时，转义后的下一个字符会被吞掉，
  导致 `==`、赋值及包含这些字符的源文件出现错误的语法诊断。
- 新增 C++ JSON 解码单元测试及使用 `\u003d` 转义 `didOpen` 文本的 LSP 协议回归，
  验证赋值、相等比较、中文和代理对均能正确解码，诊断保持为空。

## 下载与运行

按系统和架构选择附件，使用 `SHA256SUMS` 或对应 `.sha256` 校验后解压：

```sh
bin/cial --version
bin/cial examples/hello.tjs
```

Windows 将程序名替换为 `bin/cial.exe`。服务端仍提供 `cial-lsp`、`cial-fmt`、
`cial-disasm` 和 `cial-dbg`，IntelliJ 插件与 VSCode 扩展会从正式 Release 获取对应 SDK。

## 已知限制

完整限制与 0.1.0 功能说明见 [v0.1.0 发布页](https://github.com/2468785842/Ciallang/releases/tag/v0.1.0)。
