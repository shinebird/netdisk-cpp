<script setup lang="ts">
import {computed} from 'vue'
import {bytes} from '../toolApi'
import {phases} from './preflightProgress'
import type {usePreflight} from './preflight'
const props=defineProps<{check:ReturnType<typeof usePreflight>}>()
const {progress:p,elapsed,scanned,cancel,cancelling,offline}=props.check
const count=computed(()=>Math.max(Number(scanned.value),Number(p.value?.scanned??0)))
const entries=computed(()=>Math.max(count.value,Number(p.value?.enumerated??0)))
</script>
<template>
  <div class="preflight-progress">
    <strong role="status">{{cancelling?'正在取消预检…':p?phases[p.phase]:'正在预检…'}}</strong>
    <span>已用 {{elapsed}} 秒<span v-if="elapsed&&entries"> · 平均 {{Math.round(entries/elapsed).toLocaleString()}} 项/秒</span></span>
    <p>已枚举 {{entries}} 项 · 已扫描 {{count}} 项<span v-if="p"> · 目标已核对 {{p.checked}} 项</span></p>
    <template v-if="p">
  <p v-if="p.candidateFiles&&p.candidateFiles!=='0'">已比较 {{p.comparedFiles}} / {{p.candidateFiles}} 个 · 候选 {{p.candidateBytes}} 字节 · 源端读取 {{p.sourceHashedBytes}} 字节 · 目标读取 {{p.destinationHashedBytes}} 字节</p>
          <p>普通文件 {{p.files}} · 目录 {{p.directories}} · 硬链接 {{p.hardLinks}} · 软链接 {{p.symbolicLinks}}</p>
      <p>逻辑大小 {{bytes(+p.logicalBytes)}} · 打包前数据 {{bytes(+p.payloadBytes)}} · {{p.errors}} 个错误，{{p.warnings}} 个提醒</p>
    </template>
    <small v-if="offline">实时通知不可用，正在定期查询进度。</small>
    <button type="button" :disabled="cancelling" @click="cancel">取消预检</button>
  </div>
</template>
<style scoped>
.preflight-progress{line-height:1.6;overflow-wrap:anywhere;font-variant-numeric:tabular-nums}
.preflight-progress strong{color:#145591;margin-right:1em}
.preflight-progress p{margin:.3em 0}
.preflight-progress small{display:block}
</style>
