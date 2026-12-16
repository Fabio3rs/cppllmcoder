local calc = mcp.calc("a", "b")
local total = calc.subtract(calc.multiply(3, 15), 3)
return {total = total, per_person = calc.divide(total, 2)}
