#pragma once

#include <string_view>

namespace litrity::detail
{
inline constexpr std::string_view kStandardCMathSource = R"litrity(
fn pair(realPart:f64, imaginaryPart:f64)->complex.Complex64
    local result:complex.Complex64
        real = realPart;
        imaginary = imaginaryPart;
    result end
    return result;
pair end

// Both products are integers no larger than 2^52; their sum/difference fits exactly in binary64.
fn boundedInteger(value:f64)->bool
    local integer:i32=0;
    return math.abs(value)<=67108864.0 && i32.tryFromExact(value,ref(integer));
boundedInteger end

fn exactProduct(a:complex.Complex64,b:complex.Complex64,output:ref complex.Complex64)->bool
    if !boundedInteger(a.real) || !boundedInteger(a.imaginary) ||
       !boundedInteger(b.real) || !boundedInteger(b.imaginary)
        return false;
    if end
    output=pair(a.real*b.real-a.imaginary*b.imaginary,a.real*b.imaginary+a.imaginary*b.real);
    return true;
exactProduct end

fn axisPower(base:complex.Complex64,exponent:i32,minimum:i32,maximum:i32,output:ref complex.Complex64)->bool
    local axis:i32=0;
    local value:f64=base.real;
    if base.imaginary!=0.0
        if value!=0.0
            return false;
        if end
        axis=1;
        value=base.imaginary;
    if end
    if value==0.0
        return false;
    if end
    if value<0.0
        axis=axis+2;
    if end
    local scale:i32=0;
    if math.frexp(math.abs(value),ref(scale))!=0.5
        return false;
    if end
    local power:i64=i64(scale-1)*i64(exponent);
    if power<i64(minimum) || power>i64(maximum)
        return false;
    if end
    local amplitude:f64=math.ldexp(1.0,i32(power));
    local quadrant:i32=(axis*((exponent%4+4)%4))%4;
    if quadrant==0
        output=pair(amplitude,0.0);
    else
        if quadrant==1
            output=pair(0.0,amplitude);
        else
            if quadrant==2
                output=pair(-amplitude,0.0);
            else
                output=pair(0.0,-amplitude);
            if end
        if end
    if end
    return true;
axisPower end

fn exactPower(base:complex.Complex64,exponent:complex.Complex64,minimum:i32,maximum:i32,
              output:ref complex.Complex64)->bool
    if (exponent.real==0.0 && exponent.imaginary==0.0) || (base.real==1.0 && base.imaginary==0.0)
        output=pair(1.0,0.0);
        return true;
    if end
    local integer:i32=0;
    if !base.real.isFinite() || !base.imaginary.isFinite() ||
       exponent.imaginary!=0.0 || !i32.tryFromExact(exponent.real,ref(integer))
        return false;
    if end
    if integer==1
        output=base;
        return true;
    if end
    if axisPower(base,integer,minimum,maximum,output)
        return true;
    if end
    if integer<0
        return false;
    if end
    local factor:complex.Complex64=base;
    local result:complex.Complex64=pair(1.0,0.0);
    while integer>0
        local product:complex.Complex64=pair(0.0,0.0);
        if integer%2!=0
            if !exactProduct(result,factor,ref(product))
                return false;
            if end
            result=product;
        if end
        integer=integer/2;
        if integer>0
            if !exactProduct(factor,factor,ref(product))
                return false;
            if end
            factor=product;
        if end
    while end
    if result.real==0.0
        result.real=0.0;
    if end
    if result.imaginary==0.0
        result.imaginary=0.0;
    if end
    output=result;
    return true;
exactPower end

global fn tryPowExact(base:complex.Complex64,exponent:complex.Complex64,output:ref complex.Complex64)->bool
    return exactPower(base,exponent,-1074,1023,output);
tryPowExact end

global fn tryPowExact(base:complex.Complex32,exponent:complex.Complex32,output:ref complex.Complex32)->bool
    local computed:complex.Complex64=pair(0.0,0.0);
    if !exactPower(pair(f64(base.real),f64(base.imaginary)),pair(f64(exponent.real),f64(exponent.imaginary)),
                   -149,127,ref(computed))
        return false;
    if end
    local realPart:f32=f32(computed.real);
    local imaginaryPart:f32=f32(computed.imaginary);
    if f64(realPart)!=computed.real || f64(imaginaryPart)!=computed.imaginary
        return false;
    if end
    local result:complex.Complex32
        real=realPart;
        imaginary=imaginaryPart;
    result end
    output=result;
    return true;
tryPowExact end
)litrity";
}
