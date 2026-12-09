; tri_amp_vs, the first vertex function that reads [[amplification_id]]: the
; LLVM IR a Metal compiler would emit for
;
;     struct Vary { float4 position [[position]]; float4 color; };
;     vertex Vary tri_amp_vs(uint vid [[vertex_id]], ushort view [[amplification_id]])
;     {
;       Vary v;                        // tri_color_vs's six positions ...
;       v.color = view == 0 ? float4(1, 0, 0, 1) : float4(0, 0, 1, 1);   // ... red for view 0, blue for the rest
;       return v;
;     }
;
; Paired with tri_color_fs and drawn with -setVertexAmplificationCount: 2 into a
; two-layer pass (Draw::views, RenderPass::layers), the hardware's multiview runs
; it once per view and puts view i in layer i: layer 0 must come out red where
; the triangles are, layer 1 blue. That is the view index reaching the VS
; (VFD_CONTROL_1.REGID4VIEWID), what visionOS's compositor picks each eye's
; matrices with.
;
; Hand-written, ours, MIT: nothing in it comes from Apple. Only the SHAPE is
; Apple's convention (tri_color_vs.ll's, and the air.amplification_id input
; node of wakeboardd's vertex functions); the id is a ushort there, as here.
;
;   llvm-as tri_amp_vs.ll -o tri_amp_vs.bc
;   ir3_compiler --chip-id 0x06030500 tri_amp_vs.bc

source_filename = "tri_amp_vs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

define <{ <4 x float>, <4 x float> }> @tri_amp_vs(i32 %vid, i16 %view) local_unnamed_addr {
  %c4 = icmp eq i32 %vid, 4
  %c3 = icmp eq i32 %vid, 3
  %c2 = icmp eq i32 %vid, 2
  %c1 = icmp eq i32 %vid, 1
  %c0 = icmp eq i32 %vid, 0
  %p4 = select i1 %c4, <4 x float> <float 1.000000e+00, float 1.000000e+00, float 0.000000e+00, float 1.000000e+00>, <4 x float> <float -1.000000e+00, float 1.000000e+00, float 0.000000e+00, float 1.000000e+00>
  %p3 = select i1 %c3, <4 x float> <float 1.000000e+00, float -1.000000e+00, float 0.000000e+00, float 1.000000e+00>, <4 x float> %p4
  %p2 = select i1 %c2, <4 x float> <float -1.000000e+00, float 1.000000e+00, float 0.000000e+00, float 1.000000e+00>, <4 x float> %p3
  %p1 = select i1 %c1, <4 x float> <float 1.000000e+00, float -1.000000e+00, float 0.000000e+00, float 1.000000e+00>, <4 x float> %p2
  %p0 = select i1 %c0, <4 x float> <float -1.000000e+00, float -1.000000e+00, float 0.000000e+00, float 1.000000e+00>, <4 x float> %p1
  ; the colour by the view: red for view 0, blue for any other
  %v0 = icmp eq i16 %view, 0
  %k = select i1 %v0, <4 x float> <float 1.000000e+00, float 0.000000e+00, float 0.000000e+00, float 1.000000e+00>, <4 x float> <float 0.000000e+00, float 0.000000e+00, float 1.000000e+00, float 1.000000e+00>
  %r0 = insertvalue <{ <4 x float>, <4 x float> }> undef, <4 x float> %p0, 0
  %r1 = insertvalue <{ <4 x float>, <4 x float> }> %r0, <4 x float> %k, 1
  ret <{ <4 x float>, <4 x float> }> %r1
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.vertex = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @tri_amp_vs, !3, !6}
!3 = !{!4, !5}
!4 = !{!"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"position"}
!5 = !{!"air.vertex_output", !"generated(5colorDv4_f)", !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
!6 = !{!7, !8}
!7 = !{i32 0, !"air.vertex_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"vid"}
!8 = !{i32 1, !"air.amplification_id", !"air.arg_type_name", !"ushort", !"air.arg_name", !"view"}
