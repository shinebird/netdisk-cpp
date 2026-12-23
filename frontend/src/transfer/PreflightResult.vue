<script setup lang="ts">
import PreflightIssues from './PreflightIssues.vue'
import {saveReport} from './preflightIssues'
import PreflightProgress from './PreflightProgress.vue'
import {bytes} from '../toolApi'
import type {usePreflight} from './preflight'
const props=defineProps<{check:ReturnType<typeof usePreflight>;disabled?:boolean}>()
defineEmits<{retry:[]}>()
const {report,running,notice,failure}=props.check
const labels={READY:'预检通过',WARNING:'预检有提醒',BLOCKED:'发现阻塞项',INCOMPLETE:'仅完成部分检查'}
</script>
<template>
<section v-if="running||report||failure||notice" class="inspection" aria-label="归档预检">
  <PreflightProgress v-if="running" :check="props.check"/>
  <p v-if="notice" role="status">{{notice}}</p>
  <p v-if="failure" role="alert">{{failure}}</p>
  <template v-if="report">
    <strong role="status">{{labels[report.status]}} · {{report.errors}} 个错误，{{report.warnings}} 个提醒</strong>
    <p>源端{{report.sourceChecked?'已检查':'未完整检查'}} · 目标端{{report.destinationChecked?'已检查':'未完整检查'}}</p>
    <p v-if="report.sourceChecked">普通文件 {{report.files}} · 目录 {{report.directories}} · 硬链接 {{report.hardLinks}} · 软链接 {{report.symbolicLinks}} · 源端跳过 {{report.skipped}}</p>
    <div class="estimate" v-if="report.delta&&report.storage">
      <strong>{{report.delta.block?'块级':'文件级'}}增量预检</strong>
      <p>预计传输正文 {{bytes(+report.delta.estimatedPayloadBytes)}} / {{bytes(+report.logicalBytes)}} · 节省 {{(+report.delta.estimatedSavingBytes * 100 / Math.max(1,+report.logicalBytes)).toFixed(2)}}%</p>
      <meter aria-label="原始正文复用比例" :max="Math.max(1,+report.logicalBytes)" :value="+report.delta.estimatedSavingBytes"/>
      <p>整文件复用 {{report.delta.reusedFiles}} 个（{{bytes(+report.delta.reusedFileBytes)}}） · 块级重建 {{report.delta.patchedFiles}} 个（复用 {{bytes(+report.delta.reusedBlockBytes)}}，新内容 {{bytes(+report.delta.literalBytes)}}）</p>
      <p>完整传输 {{report.delta.fullTransferFiles}} 个（{{bytes(+report.delta.fullTransferBytes)}}），其中匹配后回退 {{report.delta.fallbackFiles}} 个</p>
      <p>预检交换 {{bytes(+report.delta.preflightExchangeBytes)}} · 签名 {{bytes(+report.delta.signatureBytes)}} · 指令 {{bytes(+report.delta.instructionBytes)}}</p>
      <p>源端读取 {{bytes(+report.delta.sourceReadBytes)}} · 目标端读取 {{bytes(+report.delta.destinationReadBytes)}} · 预计写入 {{bytes(+report.storage.plannedWriteBytes)}}</p>
      <p>最大暂存 {{bytes(+report.storage.largestStagingBytes)}} · 顺序发布预计需 {{bytes(+report.storage.minimumFreeBytes)}} · 保守预留 {{bytes(+report.storage.conservativeFreeBytes)}}</p>
      <p v-for="(disk,index) in report.storage.volumes" :key="index">卷 {{index+1}} · 保守预留 {{bytes(+disk.conservativeFreeBytes)}} · 可用 {{disk.availableBytes===undefined?'未知':bytes(+disk.availableBytes)}}</p>
      <small>正文按压缩前估算。压缩结果、TLS 流量和文件系统开销未知。正式传输会重新核对，预检不预留空间。</small>
    </div>
    <template v-if="report.contentComparison">
      <p>SHA-256 内容比较{{report.contentComparison.complete?'已完成':'未完成'}} · 非空候选 {{report.comparisonCandidates}} 个</p>
      <p>新建 {{report.contentComparison.created.files}} 个（{{report.contentComparison.created.bytes}} 字节） · 相同 {{report.contentComparison.identical.files}} 个（{{report.contentComparison.identical.bytes}} 字节）</p>
      <p>不同 {{report.contentComparison.different.files}} 个（{{report.contentComparison.different.bytes}} 字节） · 未判定 {{report.contentComparison.unresolved.files}} 个（{{report.contentComparison.unresolved.bytes}} 字节）</p>
      <p>源端读取 {{report.contentComparison.sourceRead}} 字节 · 目标端读取 {{report.contentComparison.destinationRead}} 字节</p>
      <p v-if="report.estimatedWriteBytes!==undefined">预计写入 {{report.estimatedWriteBytes}} 字节</p>
      <small>仅交换摘要。正式传输仍发送完整归档并重新核对内容。</small>
    </template>
    <template v-else-if="report.comparisonCandidates!==undefined">
      <p>待比较 {{report.comparisonCandidates}} 个文件，{{report.comparisonCandidateBytes}} 字节。预检未读取正文。</p>
      <p v-if="report.estimatedCreatedFiles">预计新建 {{report.estimatedCreatedFiles}} 个文件
        <template v-if="report.minimumWriteBytes">，至少覆盖 {{report.estimatedReplacedFiles}} 个文件，预计写入 {{report.minimumWriteBytes}}～{{report.maximumWriteBytes}} 字节</template>
        <template v-else>，全部匹配时写入 {{report.writeBytesIfMatched}} 字节</template>
      </p>
    </template>
    <p v-if="report.conflictPolicy==='skip'">目标端预计跳过 {{report.estimatedSkippedFiles}} 个文件，{{report.estimatedSkippedBytes}} 字节
      <span v-if="report.estimatedWriteBytes!==undefined"> · 预计写入 {{report.estimatedWriteBytes}} 字节</span>
      <span v-else> · 未能估算写入量</span>。仅按路径判断，以传输时的目标状态为准。</p>
    <p v-if="report.sourceChecked&&!report.delta">逻辑大小 {{bytes(+report.logicalBytes)}} · 打包前数据 {{bytes(+report.payloadBytes)}} · 已节省 {{bytes(+report.savedBytes)}}<span v-if="report.potentialKnown && +report.potentialSavedBytes > +report.savedBytes"> · 保留硬链接可节省 {{bytes(+report.potentialSavedBytes)}}</span></p>
    <p v-if="report.availableBytes">可用空间 {{bytes(+report.availableBytes)}}<span v-if="+report.fallbackBytes"> · 全部复制额外需要 {{bytes(+report.fallbackBytes)}}</span></p>
    <PreflightIssues v-if="+report.errors||+report.warnings" :report="report"/>
    <div class="report-actions">
      <button type="button" :disabled="disabled" @click="$emit('retry')">重新预检</button>
      <button type="button" @click="saveReport(report)">导出 JSON 报告</button>
      <small>导出包含现有分类和保留的相对路径样例，分享前请检查文件名。</small>
    </div>
    <small>未传输文件内容。预检不保留空间，开始传输时会重新检查。</small>
  </template>
</section>
</template>
<style scoped>
.estimate{border-left:3px solid #2474ba;background:#eff7ff;padding:.8em 1em;margin:.8em 0}
.estimate meter{display:block;width:100%;accent-color:#2474ba}

.inspection {margin:12px 0;padding:12px 16px;border-radius:10px;background:#eff6ff;color:#164e80;overflow-wrap:anywhere;font-size:14px}
p {margin:6px 0}
.report-actions {display:flex;flex-wrap:wrap;align-items:center;gap:8px;margin:12px 0 6px}
button {font:inherit;background:white;color:#145591;padding:7px 10px;border:1px solid #9bbfe2;border-radius:6px;cursor:pointer;transition:background .15s}
button:enabled:hover {background:#dfedff}
button:disabled {opacity:.6;cursor:default}
button:focus-visible {outline:2px solid #1267b3}
</style>
