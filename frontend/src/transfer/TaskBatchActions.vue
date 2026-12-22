<script setup lang="ts">
import {computed} from 'vue'
import type {ManagementAction} from './taskApi'
import {active,type Task} from './taskTypes'

const props=defineProps<{items:Task[];chosen:Task[];busy:boolean}>()
const emit=defineEmits<{select:[all:boolean];apply:[action:ManagementAction,tasks:Task[]]}>()
const all=computed(()=>props.items.length>0&&props.items.length===props.chosen.length)
const targets=computed(()=>props.chosen.length?props.chosen:props.items)
const running=computed(()=>targets.value.filter(t=>active(t)&&t.state!=='STOPPING'))
const history=computed(()=>targets.value.filter(t=>!t.hidden&&
  (props.chosen.length?!active(t)&&t.state!=='UNCERTAIN':t.state==='SUCCEEDED')))
const hidden=computed(()=>props.chosen.filter(t=>t.hidden))
</script>

<template>
<fieldset class="batch" :disabled="busy" aria-label="批量管理">
  <label><input type="checkbox" :checked="all" :disabled="!items.length"
    :indeterminate="!!chosen.length&&!all" @change="emit('select',!all)">全选当前结果</label>
  <span v-if="chosen.length">已选 {{ chosen.length }} 项</span>
  <button v-if="running.length" @click="emit('apply','stop',running)">
    {{ chosen.length?'停止所选':'停止当前结果中的活动任务' }}
  </button>
  <button v-if="history.length" @click="emit('apply','hide',history)">
    {{ chosen.length?'隐藏所选':'隐藏当前结果中的成功任务' }}
  </button>
  <button v-if="hidden.length" @click="emit('apply','show',hidden)">恢复所选</button>
  <button v-if="chosen.length" @click="emit('select',false)">取消选择</button>
</fieldset>
</template>

<style scoped>
.batch{border:1px solid #cde1f5;border-radius:12px;background:#f3f8ff;padding:10px 14px;display:flex;
  align-items:center;gap:10px;flex-wrap:wrap;min-width:0;margin:0 0 14px;color:#164e83}
label{display:flex;align-items:center;gap:7px;min-height:42px;cursor:pointer}
span{font-size:14px}
</style>
