<script setup lang="ts">
import {ref} from 'vue'
import type {Task} from './taskTypes'
import RateInput from './RateInput.vue'
const props=defineProps<{task:Task;save:(task:Task,rate:number)=>Promise<void>;disabled:boolean}>()
const base=ref<Task>(),rate=ref<number>(),busy=ref(false),error=ref('')
function edit(){
  base.value={...props.task}
  rate.value=props.task.limitBytesPerSecond
  error.value=''
}
async function submit(){
  if(!base.value||rate.value===undefined||Number.isNaN(rate.value))return
  busy.value=true
  try{
    await props.save(base.value,rate.value)
    base.value=undefined
  }catch(e){error.value=e instanceof Error?e.message:'请刷新后重试。'}
  finally{busy.value=false}
}
</script>
<template>
<button v-if="!base" type="button" class="plain" :disabled="disabled" @click="edit">调整限速</button>
<div v-else class="adjust">
  <RateInput v-model="rate" :initial="base.limitBytesPerSecond"/>
  <span v-if="base.limitVersion!==task.limitVersion" role="alert">限速已更新，请取消后重新调整。</span>
  <span v-else-if="error" role="alert">{{ error }}</span>
  <button type="button" :disabled="busy||disabled||base.limitVersion!==task.limitVersion||rate===undefined||Number.isNaN(rate)" @click="submit">保存限速</button>
  <button type="button" class="plain" :disabled="busy" @click="base=undefined">取消</button>
</div>
</template>
<style scoped>
.adjust{padding:.85rem;display:flex;align-items:center;gap:.6rem;flex-wrap:wrap;border-radius:.6rem;background:#edf6ff}
[role=alert]{color:#a52932}
</style>
