# ZYX 离线缩容实验交接 · 2026-11-30

这是 Dot Linux 云环境的**实验快照**，不是主分支补丁建议，也不是待部署版本。文件仅用于用户指定的 ZYX Codex 云环境中恢复和复跑。本 Git 分支只保存实验补丁、构建源码、脚本和诊断摘要，不含数据库文件。

## 安全恢复

1. 在可用的 ZYX 云环境创建**独立实验检出**，不要覆盖已有文件或改动，不改主分支。将基线 `a1363328b8d95d2868f83651e43d4afa77cbb852`（树 `ff30fdf81c8ec49a6dc91a0ebdbf6406b1d0f737`）检出到本目录的 `repo/`。仅当基线正确和工作区干净时才继续；如果远端无法提供该精确提交，不得把补丁盲用于 main。
2. 在本目录运行 `sha256sum -c SHA256SUMS`。在独立检出里运行 `git -C repo apply --check "$PWD/engine-a1363328.experimental.patch"`，再以同一命令去掉 `--check` 应用五文件实验补丁。运行 `git -C repo diff --check`。
3. 依照仓库构建方法准备 CMake、Ninja、C++20、ANTLR C++ 4.13.2、LZ4、Boost.Container 开发头、Zlib 与 Zstd 开发依赖。若现场已有 Conan 工具链或 CMake 安装路径，用本机实际位置。对独立子目录执行：

   ```bash
   cmake -S hybrid-event -B hybrid-event/build -G Ninja \
     -DCMAKE_BUILD_TYPE=Release -DZYX_BUILD_APPS=OFF -DZYX_BUILD_TESTS=OFF \
     -DZYX_BUILD_SHARED_LIBRARY=OFF -DZYX_BUILD_STATIC_LIBRARY=OFF \
     -DZYX_ENABLE_COVERAGE=OFF -DZYX_INSTALL_PKGCONFIG=OFF
   cmake --build hybrid-event/build -j 4 --target shadow_capacity shadow_shrink hybrid_seed hybrid_census hybrid_move zyx_scan_convert
   bash hybrid-event/regenerate-fixtures.sh
   python3 hybrid-event/offline_restore_drill.py
   python3 hybrid-event/verify-durable-view-model.py
   python3 hybrid-event/verify-compose-plan.py
   ```

   如果依赖未由环境配置提供，补上现场的 `-DCMAKE_TOOLCHAIN_FILE=...` 或 `-DCMAKE_PREFIX_PATH=...`、`-DZYX_BOOST_HEADER_DIR=...`。上传包不含 Dot 的编译目录、机器依赖或私人配置。`build.sh` 是原始 Dot 构建参考，默认假定有当地的 `deps/` 目录。重建脚本生成新的 100,000 节点、删 20% 的合成输入。原回归中的 29/32 页、页位置与 EOF 由具体物理布局决定；如果重建不匹配，应记录实际布局并补充该布局的验证，不能当作原样本的逐字节复现。较早探针可能另需本地样本。
4. 测试只对新建的副本实施搬迁、故障或截短。始终保留 `hybrid-event/revised/width*/stripe.db` 基础镜像不变。不自动覆盖原数据库。Windows 运行器在 `hybrid-event/windows-admission/`，尚未在原生 Windows 验证。

## Dot 已测和未测

- 预检在两种物理布局中准确预测 29/32 个 4 KiB 元数据页；少一页不接纳。成功副本分别 35,127,296→34,996,224、39,714,816→39,583,744 字节。
- 模拟磁盘同步错误时停止、不截短。模拟最后恢复记录未落盘且继续截短时，老恢复记录仍引用被截掉的尾段；同一内核里的同步重试不能当作真实介质恢复依据。
- 离线备份 A 含 80,000 精确键和三项属性；后来独立源库写入 B 为 80,001，恢复备份和缩容结果保持 A。新路径已存在时不会覆盖。样本用的三份全尺寸副本有额外临时空间，不是生产建议。
- 旧客户端可绕过协作锁，Linux 内核租约会超时，不开启在线缩容。真实块设备写回故障、原生 Windows/macOS 和生产策略都未验证。备份是实验数据库，不涉及用户正式库。
