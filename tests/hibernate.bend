import Base
import ../src/vmm/snapfile.bend as S
import ../src/lib/u64.bend as U
import ./t.bend as T

def layout(ps: +List<S.Piece>) -> Bool:
  match ps:
    case Con{S.PBytes{at, magic}, Con{S.PRam{off}, Nil{}}}:
      U.U64.is_eq(at, U.U64.zero()) && U.U64.is_eq(off, U.U64{0, 65536})
        && Bool.not(S.Snapf.magic_is(magic, S.Snapf.magic()))
    case _:
      False{}

def main() -> IO(Unit):
  do IO<Unit>:
    T.ok("private hibernation header and aligned RAM only", layout(S.Snapf.hibernate()))
    T.ok("hibernation wire plan for the host", S.Snapf.magic_is(S.Snapf.pieces.wire(S.Snapf.hibernate()),
      [0, 0, 0, 8, 66, 86, 77, 72, 73, 66, 48, 49, 4, 0, 65536]))
