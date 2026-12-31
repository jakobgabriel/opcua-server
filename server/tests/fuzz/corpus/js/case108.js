{let o={};for(let i=0;i<500;i++)o["k"+i]=i;let t=0;for(const k in o)t+=o[k];delete o.k250;[t,o.k499,o.k250,Object.keys(o).length]
}