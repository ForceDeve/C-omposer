/*
 * run.h — the operations check.c wires Code nodes to (run.c, native.c).
 */
#pragma once

#include "cm7i.h"
#include "audio.h"

typedef part  part_t;
typedef sound sound_t;

Obj  *obj_wrap_part(part p);
Obj  *obj_wrap_sound(sound s);
Obj  *obj_unique(Obj **slot, ObjKind k);
void  ctx_forget_thread(void);

Val     load_val(Type *t, const void *m);
void    store_val(Type *t, void *m, Val v);
int64_t wrap_int(TypeKind k, int64_t v);
void    init_from(Ctx *x, Code *e, Type *t, void *m);
void    discard(Ctx *x, Code *e);
Val     arith(Ctx *x, int op, TypeKind k, Val a, Val b);
float  *voice_memory_for(Ctx *x, int floats);

#define DECL_LOADERS(K) Val ev_lload_##K(Code *, Ctx *); Val ev_gload_##K(Code *, Ctx *);
DECL_LOADERS(u8) DECL_LOADERS(i8) DECL_LOADERS(i16) DECL_LOADERS(u16) DECL_LOADERS(i32)
DECL_LOADERS(u32) DECL_LOADERS(i64) DECL_LOADERS(f64) DECL_LOADERS(f32) DECL_LOADERS(ptr)

Val ev_const(Code *, Ctx *);
Val ev_lagg(Code *, Ctx *);
Val ev_gagg(Code *, Ctx *);
Val ev_load(Code *, Ctx *);
Val ev_load_self(Code *, Ctx *);
Val ev_objfield(Code *, Ctx *);

void *ad_local(Code *, Ctx *, Ptr *);
void *ad_global(Code *, Ctx *, Ptr *);
void *ad_box(Code *, Ctx *, Ptr *);
void *ad_keep(Code *, Ctx *, Ptr *);
void *ad_member(Code *, Ctx *, Ptr *);
void *ad_rmember(Code *, Ctx *, Ptr *);
void *ad_index(Code *, Ctx *, Ptr *);
void *ad_rindex(Code *, Ctx *, Ptr *);
void *ad_pindex(Code *, Ctx *, Ptr *);
void *ad_deref(Code *, Ctx *, Ptr *);
void *ad_arrow(Code *, Ctx *, Ptr *);
void *ad_vmember(Code *, Ctx *, Ptr *);
void *ad_sample(Code *, Ctx *, Ptr *);
void *ad_event(Code *, Ctx *, Ptr *);
void *ad_objfield(Code *, Ctx *, Ptr *);

Ptr pv_null(Code *, Ctx *);
Ptr pv_addr(Code *, Ctx *);
Ptr pv_decay(Code *, Ctx *);
Ptr pv_load(Code *, Ctx *);
Ptr pv_lload(Code *, Ctx *);
Ptr pv_gload(Code *, Ctx *);
Ptr pv_cond(Code *, Ctx *);
Ptr pv_assign(Code *, Ctx *);
Ptr pv_agg(Code *, Ctx *);
Ptr pv_retain(Code *, Ctx *);
Ptr pv_call(Code *, Ctx *);
Val ev_ptr_eq(Code *, Ctx *);
Val ev_ptr_bool(Code *, Ctx *);

Val ev_add_i(Code *, Ctx *); Val ev_sub_i(Code *, Ctx *); Val ev_mul_i(Code *, Ctx *);
Val ev_div_i(Code *, Ctx *); Val ev_mod_i(Code *, Ctx *);
Val ev_add_f(Code *, Ctx *); Val ev_sub_f(Code *, Ctx *); Val ev_mul_f(Code *, Ctx *);
Val ev_div_f(Code *, Ctx *);
Val ev_arith(Code *, Ctx *);
Val ev_cmp(Code *, Ctx *);
Val ev_neg_i(Code *, Ctx *); Val ev_neg_f(Code *, Ctx *);
Val ev_not(Code *, Ctx *); Val ev_bitnot(Code *, Ctx *);
Val ev_and(Code *, Ctx *); Val ev_or(Code *, Ctx *);
Val ev_cond(Code *, Ctx *);
Val ev_comma(Code *, Ctx *);
Val ev_i2f(Code *, Ctx *); Val ev_u2f(Code *, Ctx *); Val ev_f2i(Code *, Ctx *);
Val ev_i2i(Code *, Ctx *); Val ev_f2b(Code *, Ctx *); Val ev_i2b(Code *, Ctx *);
Val ev_ref2b(Code *, Ctx *); Val ev_f2f32(Code *, Ctx *);

Val ev_dur_add(Code *, Ctx *); Val ev_dur_scale(Code *, Ctx *); Val ev_dur_neg(Code *, Ctx *);
Val ev_dur_ticks(Code *, Ctx *); Val ev_dur_secs(Code *, Ctx *); Val ev_dur_div(Code *, Ctx *);
Val ev_dur_cmp(Code *, Ctx *); Val ev_ticks2dur(Code *, Ctx *); Val ev_secs2dur(Code *, Ctx *);
Val ev_dur_opassign(Code *, Ctx *);

Val ev_assign(Code *, Ctx *);
Val ev_assign_lf(Code *, Ctx *);
Val ev_assign_li(Code *, Ctx *);
Val ev_assign_ref(Code *, Ctx *);
Val ev_assign_agg(Code *, Ctx *);
Val ev_opassign(Code *, Ctx *);
Val ev_incdec(Code *, Ctx *);
Val ev_retain(Code *, Ctx *);
Val ev_tmember(Code *, Ctx *);
Val ev_build(Code *, Ctx *);
Val ev_strinit(Code *, Ctx *);

Val ev_call(Code *, Ctx *);
Val ev_fcall(Code *, Ctx *);
Val ev_ncall(Code *, Ctx *);

int ex_expr(Code *, Ctx *);
int ex_block(Code *, Ctx *);
int ex_if(Code *, Ctx *);
int ex_while(Code *, Ctx *);
int ex_do(Code *, Ctx *);
int ex_for(Code *, Ctx *);
int ex_repeat(Code *, Ctx *);
int ex_break(Code *, Ctx *);
int ex_continue(Code *, Ctx *);
int ex_return(Code *, Ctx *);
int ex_switch(Code *, Ctx *);
int ex_decl(Code *, Ctx *);
int ex_keep_enter(Code *, Ctx *);
int ex_keep_decl(Code *, Ctx *);

/* intrinsics (native.c) */
Val ev_printf(Code *, Ctx *);
void show_value(Ctx *x, Type *t, const void *mem, char *buf, size_t size);
void ex_show_hook(Code *, Ctx *);
Val ev_agg_addr(Code *, Ctx *);
int ex_ginit(Code *, Ctx *);
int ex_box_param(Code *, Ctx *);
int ex_nop(Code *, Ctx *);
void *func_c_pointer_sig(Ctx *x, Func *f, FuncSig *csig);
Val ev_strindex(Code *, Ctx *);
Val ev_pass(Code *, Ctx *);
Ptr pv_load_self(Code *, Ctx *);
Ptr pv_pass(Code *, Ctx *);
int ex_decl_f(Code *, Ctx *);
int ex_decl_i(Code *, Ctx *);
int ex_decl_scalar(Code *, Ctx *);
Val ev_addassign_lf(Code *, Ctx *);
int ex_return_scalar(Code *, Ctx *);
Val ev_load_f32_self(Code *, Ctx *);
#define DECL_FUSED(N) Val ev_##N##_lk(Code *, Ctx *); Val ev_##N##_kl(Code *, Ctx *); Val ev_##N##_ll(Code *, Ctx *); \
    Val ev_##N##_xk(Code *, Ctx *); Val ev_##N##_kx(Code *, Ctx *); Val ev_##N##_lx(Code *, Ctx *); Val ev_##N##_xl(Code *, Ctx *);
DECL_FUSED(addf) DECL_FUSED(subf) DECL_FUSED(mulf) DECL_FUSED(divf)
#define DECL_CMPS(N) Val ev_##N##_f(Code *, Ctx *); Val ev_##N##_i(Code *, Ctx *); Val ev_##N##_fk(Code *, Ctx *); Val ev_##N##_ik(Code *, Ctx *);
DECL_CMPS(lt) DECL_CMPS(gt) DECL_CMPS(le) DECL_CMPS(ge) DECL_CMPS(eq) DECL_CMPS(ne)
int ex_expr_plain(Code *, Ctx *);
Val ev_inc_li(Code *, Ctx *);
Val ev_addassign_li(Code *, Ctx *);
Val ev_call_simple(Code *, Ctx *);
Val ev_vf32_l(Code *, Ctx *);
Val ev_u32_add(Code *, Ctx *); Val ev_u32_sub(Code *, Ctx *); Val ev_u32_mul(Code *, Ctx *);
Val ev_u32_xor(Code *, Ctx *); Val ev_u32_and(Code *, Ctx *); Val ev_u32_or(Code *, Ctx *);
Val ev_u32_shl(Code *, Ctx *); Val ev_u32_shr(Code *, Ctx *);
Val ev_opassign_lu32(Code *, Ctx *);
void *ad_lindex(Code *, Ctx *, Ptr *);
void *ad_gindex(Code *, Ctx *, Ptr *);
EvalFn native_shape_ev(Func *f);
/* native.c: calls bound to a shape */
Val ev_sh_f0(Code *, Ctx *); Val ev_sh_f1(Code *, Ctx *); Val ev_sh_f2(Code *, Ctx *); Val ev_sh_f3(Code *, Ctx *);
Val ev_sh_f4(Code *, Ctx *); Val ev_sh_fffi(Code *, Ctx *); Val ev_sh_d1(Code *, Ctx *); Val ev_sh_d2(Code *, Ctx *);
Val ev_sh_f_pf(Code *, Ctx *); Val ev_sh_v_pf(Code *, Ctx *); Val ev_sh_p_f(Code *, Ctx *);
/* jit.c */
bool jit_func(Program *p, Func *f);
void jit_free(Func *f);
void jit_fail(Ctx *x, int64_t line, int64_t code, int64_t a, int64_t b);
void jit_enter(Ctx *x, Func *f, unsigned char *nf);
void jit_enter_ret(Ctx *x, Func *f, unsigned char *nf, unsigned char *retp);
void jit_enter_refs(Ctx *x, Func *f, unsigned char *nf, unsigned char *retp);
void jit_keep_enter(Ctx *x, int64_t words, unsigned char **slot);
int64_t jit_f2i(double f);
Val jit_discard(Code *c, Ctx *x);
