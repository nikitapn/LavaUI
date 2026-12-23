(* Regression test: sub-word integer arithmetic.
 *
 * ST only has 32-bit INT, but the LLVM optimiser narrows freely -- given a
 * value it can prove fits in a byte, `x MOD 97` becomes
 *
 *     trunc i32 -> i8 ; urem i8 ; zext i8 -> i32
 *
 * Both emitters used to lower every trunc/zext as if it were i1 (BOOL), so
 * `x MOD 97` silently became `(x AND 1) MOD 97`. The values below are chosen so
 * that any width mishandling changes the result: they straddle the i8 and i16
 * boundaries and mix signed and unsigned uses.
 *)

FUNCTION ModMix : INT
VAR_INPUT
    x : INT;
END_VAR
    (* the optimiser proves x is small here and narrows the arithmetic *)
    ModMix := (x MOD 97) + (x MOD 251) * 2 + (x MOD 32749) * 3;
END_FUNCTION

FUNCTION Signed : INT
VAR_INPUT
    x : INT;
END_VAR
VAR
    d : INT;
END_VAR
    (* signed comparisons on values that would look positive if the high bits
       were left dirty *)
    d := x - 200;
    IF d < 0 THEN
        Signed := -d;
    ELSE
        Signed := d;
    END_IF;
END_FUNCTION

PROGRAM Narrow
VAR
    i, acc : INT;
END_VAR
    FOR i := 1 TO 300 DO
        acc := acc + ModMix(i);
    END_FOR;
    PRINT_INT(acc);

    acc := 0;
    FOR i := 0 TO 400 DO
        acc := acc + Signed(i);
    END_FOR;
    PRINT_INT(acc);

    (* boundary values around the i8 / i16 widths *)
    PRINT_INT(ModMix(127));
    PRINT_INT(ModMix(128));
    PRINT_INT(ModMix(255));
    PRINT_INT(ModMix(256));
    PRINT_INT(ModMix(32767));
    PRINT_INT(ModMix(32768));
    PRINT_INT(Signed(0));
    PRINT_INT(Signed(199));
    PRINT_INT(Signed(200));
    PRINT_INT(Signed(201));
END_PROGRAM

(* EXPECT:
214663
40200
665
671
834
840
406
412
200
1
0
1
*)
