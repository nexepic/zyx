# A718 私有关系索引事务入口与普通计划对照

Release libzyx.a 的已定义符号证实这些接口已经编译，见 symbols。源码中 SchemaAndAdministration.inc 412–507 已把同一个原生 transaction 的 catalog session、createIndexDefinition、BulkBTreeBuilder::planNativeTree、stageScalarIndexCreate 和 commitNativeGraphWriteTransaction 串在一起，用于成员索引。关系单字段属性定义的编码约束允许 EDGE/PROPERTY、label_token_id=0。可取的试验方式是仅在空合成库内持有同一原生发布锁，以同一事务暂存这样的定义及真实空树，再提交并通过正常关系写路径维护。不能把成员索引的回填直接用作属性回填。backend 的提交入口和相关状态是 private，A645 的独立工具先例用 -fno-access-control 编译私有访问；没有发现可直接复用的关系属性维护驱动。接口组合及关系维护生命周期尚未运行。

可用 32174080 B，高于 24 MiB 保留线 7008256 B。A643 已验证同一 archive 的仅 backend 入口探针实际占 9904128 B。它不是本工具的精确大小或理论下界，但目前没有证据能证明新的完整存储探针及临时空间可落在现余量内。未做链接或新建关系索引。封存 A716 的接入验证，等具备已签小工具或可验证的安全空间。没有新的漏项证据。

替代诊断复用已签 SDK 对 A559 两份 4K 独立副本执行 PROFILE 和 EXPLAIN。矛盾区间 e.i>=3 AND e.i<3 返回 COUNT 0 / MAX NULL，窄区间 e.i>=2 AND e.i<3 返回 1 / 2。四格均为 Aggregate → Filter → Traversal，均处理 4094 batch rows、解码 4094 个投影属性；交错/分组各自两种区间的引擎 buffer 读一致，1204224/692224 B。单次 PROFILE 用于计数，无 nohook 性能结论。可作为后续计划资格对照；不能直接将矛盾谓词替换为空结果，路径鉴权、资源和错误顺序都仍在原合同内。两个副本与母本 SHA 一致后清退。
