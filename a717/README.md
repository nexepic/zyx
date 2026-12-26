# A717 关系单字段标量索引原生维护验证

公开入口未打通。使用签名 a675/driver 在 A559 交错、分组两份 4K 无约束签名图的独立副本上执行。每份关系查询成功返回 COUNT 4094、MAX 103967。两种关系索引语法均在关系连字符处被解析器拒绝，期望 ON。节点索引语法通过解析，随后到达只读事务的正常写入限制。A715 的独立可写 SDK 收据已证明相同节点 DDL 成功。四次关系 DDL 拒绝均发生在写维护之前，无法据此推断关系树正确性。

每份副本 EOF 和宿主分配保持 3407872 B，文件 SHA 与母本相同后清退。此处为拒绝路径的实测，关系索引创建、维护、删除的成本未测。probe.py 可在空间检查通过时串行复现。

## 源码结论

下列路径相对 zyx-source139/config145/input/src。

* query/parser/cypher/ir/CypherASTBuilder.cpp 493–526 的两类 CREATE INDEX 均提取节点标签。query/execution/LogicalPlanSchemaRuntime.cpp 128–141 明确调用 createLogicalNodeIndexWithCheckpoint。可见的定义编码器支持 IDEK_EDGE 单字段属性定义，见 storage/relocatable/schema/IndexDefinition.cpp 81–101。定义可编码与公开创建资格分别成立于不同层。
* storage/relocatable/entity/NativeScalarIndexMutationPlanner.cpp 121–137 以库 ID、代和 index ID 记录根存在性。220–231 和 306–320 的扫描、增量路径均跳过未发布根。若有定义但无根，这些调用不会自动补首键。
* 节点 DDL 采用 storage/relocatable/backend/backend_runtime/SchemaAndAdministration.inc 797–824 的 BulkBTreeBuilder::planNativeTree。storage/relocatable/index/BulkBTreeBuilder.cpp 252–258 在空输入也建空叶，355–384 将该页纳入根和池规划。storage/relocatable/entity/NativeGraphWriteCommit.cpp 1358–1379 把新根交同一次发布。A716 提出的空输入无根风险不能直接套到该 builder。
* storage/relocatable/index/btree_mutation/TransactionOverlay.inc 812–835 明确支持最终删除后保留空根，源池不能容纳 COW 时重建空根并退役旧树。这是通用标量树代码证据。专门关系属性索引的发布与重插仍待验证。

现有可运行 SDK 和已签 storage 诊断未找到能以真实事务创建、维护并全量遍历关系属性标量树的入口。当前多出安全线不足 7 MiB，已知完整 SDK 单输出约 16.55 MB，尚未计链接临时空间。停止于公开入口与源码证据，不改引擎或建立新 DDL。尚无真实漏项证据。首插、末键再插、异型、重复、批量、旧视图、回滚、重开、索引成本和真实预算取消均未验收。
