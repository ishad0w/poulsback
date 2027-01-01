#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// An integer and a Boolean constant table, too large for if-else trees: both lie in memory.
// instructions-at-most 23
varying vec4 v;
void main()
{
    int table[400] = int[400](
        422, 346, -19, 587, -346, -888, 46, -776, 27, 695, 495, -60, -553, -808, -832, 223, 811,
        814, 162, 257, -184, -708, 567, -755, -415, 744, 105, -712, 65, -790, 498, -402, 419,
        -797, 118, -87, 700, -777, -802, -377, 806, -66, 13, -274, 411, -795, 892, -823, -502,
        -533, 524, 141, 411, -76, -515, 188, -422, -728, -258, 719, -679, -723, 209, -569, 325,
        -746, 854, 595, -461, 379, -865, 3, 205, -168, 96, -34, 270, 673, -129, 169, 380, -629,
        586, -875, 648, -271, 510, 19, 792, -442, 235, -664, -616, -262, 89, -721, 697, 681, -361,
        778, -76, -260, -629, -635, 199, -733, 65, -399, 527, -728, 735, -23, 281, 464, -398,
        -336, -775, 108, 534, -391, -802, 540, -491, 730, -315, -135, -699, -753, -39, 675, -258,
        -123, 640, 675, 238, -900, -315, 439, 655, -631, 277, -843, 5, -607, 772, 508, 442, 700,
        -862, 590, -804, 536, -25, -352, -682, 763, 749, -117, 250, -634, -243, -765, -273, -554,
        -619, -363, 119, 484, -239, -316, -831, -770, 210, 664, 613, 241, -843, -844, -651, -797,
        -634, 792, -169, -8, 860, -372, 353, -866, -427, 180, -22, -644, -158, -488, -224, -167,
        -875, -566, 296, 368, 793, -566, 588, -705, -351, 186, 340, -550, 391, 552, -606, 13, 666,
        -11, 727, -21, -658, -218, -251, 13, -433, 44, 321, -11, -549, 4, -801, 671, 468, -572,
        190, 69, 106, 320, -897, -688, -641, 767, 841, -41, 503, -793, -475, -898, -833, 281,
        -418, 87, 543, -175, -96, 50, -459, -488, -333, 782, -489, -279, 251, 156, -169, 665, 638,
        708, -406, -150, -180, 756, -392, 767, 458, 820, 840, -773, 365, 112, -80, -185, -608,
        -608, 803, -412, 103, -119, -823, -708, -553, -87, -698, 643, 569, -324, -492, 731, 732,
        646, -237, 77, 498, 62, 867, 193, 376, -714, 739, -493, -130, 510, -880, -688, 148, 339,
        301, 371, -522, 765, -104, -855, -251, 488, -845, 349, -261, 151, -116, 126, 75, 217, 540,
        514, -83, 21, 713, 770, 286, 518, 241, 472, -775, 199, -600, 735, -47, -157, 315, -859,
        491, 676, 169, -477, -319, -314, -741, -845, -722, 684, -172, 350, 288, 867, 655, 563,
        -54, -272, -871, -338, 566, -420, -753, -823, 642, -720, 472, -285, -181, 508, 740, 816,
        612, 340, 351, 250, -473, 89, 158, -712, -653, -411, -200, 709, 214, -33, -95, -894, 474,
        -101, -126, -536, 637, 437);
    bool odd[400] = bool[400](
        true, false, false, false, true, false, true, true, true, false, false, false, true, true,
        true, false, true, true, true, false, false, true, false, false, true, false, false,
        false, true, false, true, false, true, true, true, false, true, false, true, false, true,
        false, true, true, false, true, true, false, true, false, false, true, false, true, true,
        true, true, true, true, false, true, false, true, false, false, true, true, false, true,
        true, true, true, false, false, true, false, true, true, false, false, false, true, true,
        false, true, true, false, false, false, true, false, false, true, true, false, false,
        true, false, false, true, false, false, true, true, false, false, false, true, false,
        true, true, false, true, false, true, true, false, true, false, false, true, false, true,
        true, false, false, true, true, true, true, false, true, true, false, false, false, true,
        true, true, true, false, true, false, true, false, false, true, true, true, false, false,
        true, true, true, false, false, false, false, true, true, false, true, false, true, false,
        true, false, true, false, false, true, false, true, false, false, false, true, true, true,
        false, true, true, false, true, false, true, true, true, false, false, false, true, false,
        true, true, false, true, true, true, false, true, false, true, false, false, true, true,
        false, true, false, true, true, false, false, false, false, false, false, true, true,
        false, true, true, false, true, true, false, true, true, true, true, false, true, true,
        false, true, true, true, false, false, true, false, false, false, true, true, false,
        false, false, false, false, true, true, false, true, true, false, true, false, false,
        false, true, false, false, true, false, true, true, false, true, true, true, true, false,
        true, false, false, false, false, false, true, true, false, false, true, false, false,
        true, true, false, false, true, true, true, false, true, true, false, true, false, true,
        true, false, true, false, false, true, true, true, true, true, true, false, false, true,
        false, true, false, false, false, false, false, false, true, false, false, false, false,
        true, true, false, false, true, false, true, true, false, true, false, false, false, true,
        true, true, false, true, false, false, true, true, false, false, false, true, true, true,
        false, false, false, false, true, true, false, false, false, false, false, true, true,
        true, false, true, true, false, true, true, false, true, false, false, true, false, false,
        true, false, true, false, false, false, false, true, true, false, true, true, true, true,
        false, true, false);
    int k = int(clamp(v.x, 0.0, 1.0) * 399.0);
    gl_FragColor = vec4(float(table[k]) * 0.001, odd[k] ? v.y : v.z, v.z, v.w);
}
