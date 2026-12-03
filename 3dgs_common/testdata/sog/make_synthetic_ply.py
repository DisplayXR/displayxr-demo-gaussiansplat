import struct, random, math, sys
random.seed(7)
N=1500
props=['x','y','z','nx','ny','nz','f_dc_0','f_dc_1','f_dc_2']+[f'f_rest_{i}' for i in range(9)]+['opacity','scale_0','scale_1','scale_2','rot_0','rot_1','rot_2','rot_3']
hdr='ply\nformat binary_little_endian 1.0\nelement vertex %d\n'%N+''.join('property float %s\n'%p for p in props)+'end_header\n'
out=open(sys.argv[1],'wb'); out.write(hdr.encode())
for i in range(N):
    x,y,z=[random.uniform(-2,2) for _ in range(3)]
    dc=[random.uniform(-1.5,1.5) for _ in range(3)]
    rest=[random.uniform(-0.3,0.3) for _ in range(9)]
    op=random.uniform(-4,6)
    sc=[random.uniform(-5,-1) for _ in range(3)]
    q=[random.gauss(0,1) for _ in range(4)]; n=math.sqrt(sum(a*a for a in q)); q=[a/n for a in q]
    out.write(struct.pack('<%df'%len(props),x,y,z,0,0,0,*dc,*rest,op,*sc,*q))
out.close()
