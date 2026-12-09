; tri_amp_fs, the first fragment function that reads [[amplification_id]]: the
; LLVM IR a Metal compiler would emit for
;
;     struct Vary { float4 position [[position]]; float4 color; };
;     fragment float4 tri_amp_fs(Vary in [[stage_in]], ushort view [[amplification_id]])
;     {
;       return view == 0 ? in.color : float4(0, 0, 1, 1);   // the VS's colours for view 0, blue for the rest
;     }
;
; Paired with tri_color_vs (which does not read its view) and drawn with
; -setVertexAmplificationCount: 2 into a two-layer pass: layer 0 must come out
; in tri_color_vs's interpolated colours, layer 1 blue everywhere the quad
; covers. That is the view reaching the FS through the VPC (a flat
; VARYING_SLOT_VIEW_INDEX input at VPC_CNTL_0.VIEWIDLOC) beside an ordinary
; varying.
;
; Hand-written, ours, MIT: nothing in it comes from Apple. Only the SHAPE is
; Apple's convention (tri_color_fs.ll's, and tri_amp_vs.ll's ushort
; air.amplification_id input).
;
;   llvm-as tri_amp_fs.ll -o tri_amp_fs.bc
;   ir3_compiler --chip-id 0x06030500 tri_amp_fs.bc

source_filename = "tri_amp_fs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

define <4 x float> @tri_amp_fs(<4 x float> %color, i16 %view) local_unnamed_addr {
  %v0 = icmp eq i16 %view, 0
  %k = select i1 %v0, <4 x float> %color, <4 x float> <float 0.000000e+00, float 0.000000e+00, float 1.000000e+00, float 1.000000e+00>
  ret <4 x float> %k
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.fragment = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @tri_amp_fs, !3, !5}
!3 = !{!4}
!4 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!5 = !{!6, !7}
!6 = !{i32 0, !"air.fragment_input", !"generated(5colorDv4_f)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
!7 = !{i32 1, !"air.amplification_id", !"air.arg_type_name", !"ushort", !"air.arg_name", !"view"}
