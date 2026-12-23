<script setup lang="ts">
import {ref,watch} from 'vue'
const props=defineProps<{initial?:number;resume?:boolean}>()
const model=defineModel<number>()
const factors={'KiB/s':1024,'MiB/s':1048576,'GiB/s':1073741824,'Mbps':125000,'Gbps':125000000,'B/s':1}
type Unit=keyof typeof factors
const initial=props.initial
const unit=ref<Unit>(initial?(Object.keys(factors) as Unit[]).sort((a,b)=>factors[b]-factors[a]).find(u=>initial%factors[u]===0)??'B/s':'MiB/s')
const value=ref(initial===undefined?'':String(initial/factors[unit.value]))
watch([value,unit],()=>{
  const raw=String(value.value).trim()
  const rate=Number(raw)*factors[unit.value]
  model.value=raw===''?undefined:/^\d+$/.test(raw)&&Number.isSafeInteger(rate)?rate:NaN
})
</script>
<template>
<div class="rate-input">
  <label>传输限速
    <input v-model="value" inputmode="numeric" maxlength="16" :placeholder="resume?'沿用上次':'不限速'">
  </label>
  <select v-model="unit" aria-label="速率单位"><option v-for="(_,name) in factors" :key="name">{{ name }}</option></select>
  <small v-if="Number.isNaN(model)" role="alert">请填写有效的非负整数。</small>
  <small v-else>0 解除任务限速，仍受服务器上限约束。</small>
</div>
</template>
<style scoped>
.rate-input,.rate-input label{display:flex;align-items:center;gap:.55rem;flex-wrap:wrap}
.rate-input input,.rate-input select{width:auto;max-width:9rem;font:inherit;background:white;color:#184877;border:1px solid #b5cfea;border-radius:.45rem;padding:.5rem}
.rate-input :is(input,select):hover{border-color:#4283c4}
.rate-input :is(input,select):focus-visible{outline:2px solid #2878ca;outline-offset:2px}
.rate-input small{color:#486682}
.rate-input [role=alert]{color:#a52932}
</style>
