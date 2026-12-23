<script setup lang="ts">
import {computed,ref,watch} from 'vue'
import {saved,type Profile} from './toolApi'
const props=defineProps<{profiles:Profile[]; storageKey:string}>()
const emit=defineEmits<{change:[choice:{method:string;codec?:string;level:number}]}>()
const index=ref(0), level=ref(0)
const profile=computed(()=>props.profiles[index.value] || props.profiles[0])
watch(()=>props.profiles,profiles=>{
  const old=props.storageKey.endsWith('Links')?{} as Record<string,any>:saved('compressOptions',{} as Record<string,any>)
  const stored=saved(props.storageKey,{method:old.selectedMethod,codec:undefined,level:old[old.selectedMethod]?.selectedLevel})
  index.value=Math.max(0,profiles.findIndex(p=>p.method===stored.method && (p.codec||'')===(stored.codec||'')))
  const p=profile.value
  level.value=Number.isInteger(stored.level)&&stored.level>=p.minLevel&&stored.level<=p.maxLevel?stored.level:p.defaultLevel
  change(false)
},{immediate:true})
function change(persist=true) {
  const {method,codec}=profile.value
  const choice={method,codec,level:level.value}
  emit('change',choice)
  if(persist) localStorage.setItem(props.storageKey,JSON.stringify(choice))
}
</script>
<template><div class="pair"><label>压缩格式<select v-model.number="index" @change="level=profile.defaultLevel;change()"><option v-for="(p,i) in profiles" :key="i" :value="i">{{ p.method.toUpperCase() }}{{ p.codec?' / '+p.codec:'' }}</option></select></label>
<label>压缩级别<select v-model.number="level" :disabled="profile.minLevel===profile.maxLevel" @change="change()"><option v-for="i in profile.maxLevel-profile.minLevel+1" :key="i" :value="profile.minLevel+i-1">{{ profile.minLevel+i-1 }}</option></select></label></div></template>
