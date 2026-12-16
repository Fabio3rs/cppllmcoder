local m=mcp()
local s=0
for i=1,100 do
    s=m.sum.add{a=s,b=m.sq.multiply{a=i,b=i}}
end
return s
