{let mk=()=>{let n=0;return{inc:()=>++n,get:()=>n}};let p=mk(),q=mk();p.inc();p.inc();q.inc();[p.get(),q.get()]
}