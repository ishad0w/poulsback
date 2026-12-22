/* == and != of each kind of operand, for the adapter's marks (fs_nir.c mark_finite_compares):
 * compares of integers, Booleans and a converted integer never see two infinities and are
 * marked; of two floats (a vector's components too) they are plain. A float against a finite
 * constant is plain here too; the emitter keeps its plain difference.
 * The counts the fixture checks (tests/unit/test_fs_nir.cpp): */
// compare-marks 3 5
uniform int i, j;
uniform bool p, q;
uniform float a, b, f;
uniform vec3 u, v;

void main()
{
    gl_FragColor = vec4(
        (i == j) ? 1.0 : 0.0,
        (p != q) ? 1.0 : 0.0,
        (float(i) == f) ? 1.0 : 0.0,
        (a == b ? 1.0 : 0.0) + (u != v ? 1.0 : 0.0) + (a != 2.5 ? 1.0 : 0.0));
}
