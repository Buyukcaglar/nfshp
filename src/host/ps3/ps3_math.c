/* Correctly rounded square roots for the PS3 build.

   PSL1GHT's newlib uses its "mathfp" sqrtf/sqrt: frexp, a linear first guess, two Newton steps,
   ldexp. The result can be one unit in the last place away from the IEEE square root, which
   x86-64, ARM, glibc and the MSVC runtime all return. The game calls sqrtf throughout the
   simulation, so a PS3 and a PC racing the same seed drifted apart after a minute or two
   (runs 141-149: a one-ULP velocity difference at loop 3314 from identical inputs).

   The Cell PPE implements the optional PowerPC square-root instructions (fsqrt, fsqrts), which
   are IEEE correctly rounded, but GCC emits them only with -mpowerpc-gpopt, which -mcpu=cell does
   not include, so it calls the library. These definitions replace newlib's at link time (a
   static link takes the first definition and never pulls the library's object for these). */

float sqrtf(float value)
{
    float result;
    __asm__(".machine push\n\t.machine power4\n\tfsqrts %0,%1\n\t.machine pop" : "=f"(result) : "f"(value));
    return result;
}

double sqrt(double value)
{
    double result;
    __asm__(".machine push\n\t.machine power4\n\tfsqrt %0,%1\n\t.machine pop" : "=f"(result) : "f"(value));
    return result;
}
