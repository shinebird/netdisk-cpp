<script setup lang="ts">
import PreflightProgress from './PreflightProgress.vue'
import {bytes} from '../toolApi'
import type {usePreflight} from './preflight'
const props=defineProps<{check:ReturnType<typeof usePreflight>}>()
const {report,running,notice,failure}=props.check
const labels={READY:'预检通过',WARNING:'预检有提醒',BLOCKED:'发现阻塞项',INCOMPLETE:'仅完成部分检查'}
const issues:Record<string,string>={
  DESTINATION_EXISTS:'目标文件已存在',DESTINATION_TYPE_CONFLICT:'目标类型冲突或经过链接',
  SOURCE_MISSING:'源文件缺失',SOURCE_UNREADABLE:'无法读取源项目',SOURCE_DENIED:'无权读取源项目',
  LINK_TARGET_NOT_SELECTED:'链接目标未选中',LINK_CYCLE:'链接成环',LINK_DEPTH_EXCEEDED:'链接层数过多',
  INVALID_BASE_PATH:'基目录不匹配',UNSUPPORTED_LINK:'存在不支持的链接',UNSUPPORTED_PROFILE:'压缩参数不受支持',
  WRITE_ACCESS_UNVERIFIED:'未试写，写入权限仍需在传输时确认',LINK_CREATION_UNVERIFIED:'未尝试创建链接',
  UNSUPPORTED_LINK_RESTORE:'目标未开启链接恢复',INSUFFICIENT_SPACE:'目标可用空间可能不足',
  FALLBACK_SPACE:'链接回退为复制时空间可能不足',SKIPPED_ENTRIES:'有项目会跳过',INSPECTION_LIMIT:'已达检查上限',
  PEER_UNSUPPORTED:'对端不支持预检',DESTINATION_UNCHECKED:'未检查目标端',URL_CONTENT_UNCHECKED:'未读取归档内容',
  DUPLICATE_ARCHIVE_NAME:'归档内名称冲突',OVERLAPPING_SELECTION:'父子项目重复选择',DUPLICATE_SELECTION:'重复选择',
  DESTINATION_UNAVAILABLE:'目标不可访问',SPACE_UNKNOWN:'无法读取可用空间',TEMPORARY_SPACE_UNKNOWN:'临时空间需求未知'
}
</script>
<template>
<section v-if="running||report||failure||notice" class="inspection" aria-label="归档预检">
  <PreflightProgress v-if="running" :check="props.check"/>
  <p v-if="notice" role="status">{{notice}}</p>
  <p v-if="failure" role="alert">{{failure}}</p>
  <template v-if="report">
    <strong role="status">{{labels[report.status]}} · {{report.errors}} 个错误，{{report.warnings}} 个提醒</strong>
    <p>源端{{report.sourceChecked?'已检查':'未完整检查'}} · 目标端{{report.destinationChecked?'已检查':'未完整检查'}}</p>
    <p v-if="report.sourceChecked">普通文件 {{report.files}} · 目录 {{report.directories}} · 硬链接 {{report.hardLinks}} · 软链接 {{report.symbolicLinks}} · 跳过 {{report.skipped}}</p>
    <p v-if="report.sourceChecked">逻辑大小 {{bytes(+report.logicalBytes)}} · 打包前数据 {{bytes(+report.payloadBytes)}} · 已节省 {{bytes(+report.savedBytes)}}<span v-if="report.potentialKnown && +report.potentialSavedBytes > +report.savedBytes"> · 保留硬链接可节省 {{bytes(+report.potentialSavedBytes)}}</span></p>
    <p v-if="report.availableBytes">可用空间 {{bytes(+report.availableBytes)}}<span v-if="+report.fallbackBytes"> · 全部复制额外需要 {{bytes(+report.fallbackBytes)}}</span></p>
    <ul v-if="report.issues.length"><li v-for="(i,k) in report.issues" :key="k">{{i.severity==='ERROR'?'错误':'提醒'}} · {{issues[i.code]??i.code}} {{i.entry}}</li></ul>
    <p v-if="report.truncated">仅显示部分问题或路径。</p>
    <small>未传输文件内容。预检不保留空间，开始传输时会重新检查。</small>
  </template>
</section>
</template>
<style scoped>
.inspection {margin:12px 0;padding:12px 16px;border-radius:10px;background:#eff6ff;color:#164e80;overflow-wrap:anywhere;font-size:14px}
p,ul {margin:6px 0}
ul {padding-left:18px;max-height:12em;overflow:auto}
button:focus-visible {outline:2px solid #1267b3}
</style>
