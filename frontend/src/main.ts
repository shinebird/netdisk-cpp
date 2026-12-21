import {createApp} from 'vue'
import {watchLogin} from './session'
import Workspace from './Workspace.vue'
import './workspace.css'

const root = document.querySelector<HTMLElement>('#app')!
const loginPage=root.dataset.page==='login'
const app=createApp(Workspace,{loginPage})
if(!loginPage)watchLogin(app)
app.mount(root)
