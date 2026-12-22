<script setup lang="ts">
import {computed,nextTick,onBeforeUnmount,ref,shallowRef} from 'vue'
import {taskName,type Task} from './taskTypes'

const props=defineProps<{task:Task;save:(t:Task,name:string)=>Promise<void>;disabled:boolean}>()
const emit=defineEmits<{editing:[value:boolean]}>()
onBeforeUnmount(()=>{if(base.value)emit('editing',false)})
const base=shallowRef<Task>()
const input=ref<HTMLInputElement>(),trigger=ref<HTMLButtonElement>()
const draft=ref(''),busy=ref(false),error=ref('')
const changed=computed(()=>base.value?.nameVersion!==props.task.nameVersion)
const text=computed(()=>taskName(draft.value))
function edit(keep=false){
  base.value={...props.task}
  emit('editing',true)
  if(!keep)draft.value=props.task.displayName??''
  error.value=''
  void nextTick(()=>input.value?.focus())
}
function close(){
  if(busy.value)return
  base.value=undefined
  emit('editing',false)
  void nextTick(()=>trigger.value?.focus())
}
async function submit(clear=false){
  if(!base.value||busy.value||changed.value||props.disabled)return
  const name=clear?'':text.value
  if(name===undefined)return
  busy.value=true
  error.value=''
  try{
    await props.save(base.value,name)
  }catch(e){
    error.value=e instanceof Error?e.message:'请刷新核对任务名称。'
    return
  }finally{busy.value=false}
  close()
}
</script>

<template>
<div class="editor">
  <button ref="trigger" v-if="!base" type="button" :disabled="disabled" @click="edit()">重命名</button>
  <form v-else @submit.prevent="submit()" @keydown.esc="close">
    <label>任务名称 <input v-model="draft" ref="input" autocomplete="off" :disabled="busy"></label>
    <small>{{ [...(text??draft)].length }} / 64 · 同一账号可见，请勿填写密码或令牌。</small>
    <p v-if="text===undefined" role="alert">请使用不超过 64 个字符的单行名称。</p>
    <p v-if="changed" role="alert">名称已更新为「{{ task.displayName||'未命名' }}」。你的输入已保留。</p>
    <p v-if="error" role="alert">{{ error }}</p>
    <div class="buttons">
      <button v-if="changed" type="button" :disabled="busy" @click="edit(true)">基于最新名称继续编辑</button>
      <button v-else :disabled="busy||disabled||!text">保存</button>
      <button type="button" :disabled="busy" @click="close">取消</button>
      <button v-if="base.displayName" type="button" :disabled="busy||disabled||changed" @click="submit(true)">清除名称</button>
    </div>
  </form>
</div>
</template>

<style scoped>
.editor{margin-top:10px}
form{padding:12px;background:#f3f8ff;border-radius:10px;display:grid;gap:8px}
input{width:100%;margin-top:6px;min-width:0}
.buttons{display:flex;flex-wrap:wrap;gap:8px}
small{color:#415772}
[role=alert]{color:#9a3b12}
</style>
