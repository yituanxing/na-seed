// Read-only X11 window-tree diagnostic for the unmodified Void Xfce desktop.
// Build on the CI host with CGO_ENABLED=0; no X11 libraries or guest toolchain.
package main
import (
 "encoding/binary"
 "errors"
 "fmt"
 "io"
 "net"
 "os"
 "path/filepath"
 "strconv"
 "strings"
 "time"
)
func padded(n int) int {return (n+3)&^3}
func cookieFromAuthority(path,display string)([]byte,error) {
 f,err:=os.Open(path);if err!=nil{return nil,err};defer f.Close()
 var size [2]byte
 for {
  var family [2]byte
  if _,err=io.ReadFull(f,family[:]);err!=nil {
   if err==io.EOF{return nil,errors.New("MIT-MAGIC-COOKIE not found")}
   return nil,err
  }
  fields:=make([][]byte,4)
  for i:=range fields {
   if _,err=io.ReadFull(f,size[:]);err!=nil{return nil,err}
   n:=int(binary.BigEndian.Uint16(size[:]))
   fields[i]=make([]byte,n)
   if _,err=io.ReadFull(f,fields[i]);err!=nil{return nil,err}
  }
  if string(fields[1])==display && string(fields[2])=="MIT-MAGIC-COOKIE-1" {return fields[3],nil}
 }
}
func send(c net.Conn,b []byte)error{
 for len(b)>0 {n,e:=c.Write(b);if e!=nil{return e};if n==0{return io.ErrShortWrite};b=b[n:]}
 return nil
}
func run()error {
 display:=os.Getenv("DISPLAY");if display==""{display=":0"}
 if !strings.HasPrefix(display,":"){return fmt.Errorf("local DISPLAY required: %s",display)}
 num:=strings.SplitN(strings.TrimPrefix(display,":"),".",2)[0]
 if _,err:=strconv.Atoi(num);err!=nil{return err}
 path:=os.Getenv("XAUTHORITY")
 if path==""{home,_:=os.UserHomeDir();path=filepath.Join(home,".Xauthority")}
 cookie,err:=cookieFromAuthority(path,num)
 if err!=nil{return fmt.Errorf("Xauthority: %w",err)}
 conn,err:=net.DialTimeout("unix","/tmp/.X11-unix/X"+num,5*time.Second)
 if err!=nil{return fmt.Errorf("X11 connect: %w",err)}
 defer conn.Close()
 _=conn.SetDeadline(time.Now().Add(23*time.Second))
 name:="MIT-MAGIC-COOKIE-1"
 setup:=make([]byte,12+padded(len(name))+padded(len(cookie)))
 setup[0]='l'
 binary.LittleEndian.PutUint16(setup[2:],11)
 binary.LittleEndian.PutUint16(setup[6:],uint16(len(name)))
 binary.LittleEndian.PutUint16(setup[8:],uint16(len(cookie)))
 copy(setup[12:],name)
 copy(setup[12+padded(len(name)):],cookie)
 if err:=send(conn,setup);err!=nil{return err}
 reply:=make([]byte,8)
 if _,err=io.ReadFull(conn,reply);err!=nil{return fmt.Errorf("X11 setup: %w",err)}
 n:=int(binary.LittleEndian.Uint16(reply[6:]))*4
 if n>1<<20{return errors.New("X11 setup oversized")}
 body:=make([]byte,n)
 if _,err=io.ReadFull(conn,body);err!=nil{return err}
 if reply[0]!=1{return fmt.Errorf("X11 authentication denied (status=%d)",reply[0])}
 if len(body)<32{return errors.New("short setup success")}
 vendor:=int(binary.LittleEndian.Uint16(body[16:18]))
 roots,formats:=int(body[20]),int(body[21])
 offset:=32+padded(vendor)+8*formats
 if roots<1 || 32+vendor>len(body) || offset+4>len(body){return errors.New("X11 root screen absent")}
 root:=binary.LittleEndian.Uint32(body[offset:])
 fmt.Printf("VOID_X11_PROBE_AUTH_PASS root=0x%x roots=%d vendor=%q\n",root,roots,body[32:32+vendor])
 query:=func(window uint32)([]uint32,error){
  q:=make([]byte,8);q[0]=15
  binary.LittleEndian.PutUint16(q[2:],2)
  binary.LittleEndian.PutUint32(q[4:],window)
  if err:=send(conn,q);err!=nil{return nil,err}
  h:=make([]byte,32)
  if _,err:=io.ReadFull(conn,h);err!=nil{return nil,err}
  if h[0]!=1{return nil,fmt.Errorf("QueryTree status=%d code=%d for 0x%x",h[0],h[1],window)}
  count:=int(binary.LittleEndian.Uint16(h[16:18]))
  extra:=int(binary.LittleEndian.Uint32(h[4:8]))*4
  if extra>8192||count*4>extra{return nil,errors.New("QueryTree invalid reply length")}
  b:=make([]byte,extra)
  if _,err:=io.ReadFull(conn,b);err!=nil{return nil,err}
  ids:=make([]uint32,count)
  for i:=range ids {ids[i]=binary.LittleEndian.Uint32(b[i*4:])}
  return ids,nil
 }
 attributes:=func(window uint32)(byte,uint32,error){
  q:=make([]byte,8);q[0]=3
  binary.LittleEndian.PutUint16(q[2:],2)
  binary.LittleEndian.PutUint32(q[4:],window)
  if err:=send(conn,q);err!=nil{return 0,0,err}
  h:=make([]byte,32)
  if _,err:=io.ReadFull(conn,h);err!=nil{return 0,0,err}
  if h[0]!=1{return 0,0,fmt.Errorf("GetWindowAttributes status=%d code=%d",h[0],h[1])}
  extra:=int(binary.LittleEndian.Uint32(h[4:8]))*4
  if extra>128{return 0,0,errors.New("GetWindowAttributes reply too long")}
  more:=make([]byte,extra)
  if _,err:=io.ReadFull(conn,more);err!=nil{return 0,0,err}
  var allMasks uint32
  if len(more)>=4 {allMasks=binary.LittleEndian.Uint32(more[:4])}
  return h[26],allMasks,nil // map_state 0 unmapped,1 unviewable,2 viewable
 }
 geometry:=func(window uint32)(uint16,uint16,error){
  q:=make([]byte,8);q[0]=14
  binary.LittleEndian.PutUint16(q[2:],2)
  binary.LittleEndian.PutUint32(q[4:],window)
  if err:=send(conn,q);err!=nil{return 0,0,err}
  h:=make([]byte,32)
  if _,err:=io.ReadFull(conn,h);err!=nil{return 0,0,err}
  if h[0]!=1{return 0,0,fmt.Errorf("GetGeometry status=%d code=%d",h[0],h[1])}
  return binary.LittleEndian.Uint16(h[16:18]),
         binary.LittleEndian.Uint16(h[18:20]),nil
 }
 // X11/EWMH identity audit: a PID alone cannot establish whether the
 // stock xfdesktop created its 800x600 wallpaper window or whether the
 // real xfce4-panel's 800x27 window is mapped. All requests are READ ONLY.
 intern:=func(name string)(uint32,error){
  q:=make([]byte,8+padded(len(name)));q[0]=16;q[1]=1
  binary.LittleEndian.PutUint16(q[2:],uint16(len(q)/4))
  binary.LittleEndian.PutUint16(q[4:],uint16(len(name)))
  copy(q[8:],name)
  if err:=send(conn,q);err!=nil{return 0,err}
  h:=make([]byte,32)
  if _,err:=io.ReadFull(conn,h);err!=nil{return 0,err}
  if h[0]!=1{return 0,fmt.Errorf("InternAtom %s X11 status=%d",name,h[0])}
  return binary.LittleEndian.Uint32(h[8:12]),nil
 }
 getProperty:=func(win,atom uint32)(byte,[]byte,error){
  q:=make([]byte,24);q[0]=20
  binary.LittleEndian.PutUint16(q[2:],6)
  binary.LittleEndian.PutUint32(q[4:],win)
  binary.LittleEndian.PutUint32(q[8:],atom)
  binary.LittleEndian.PutUint32(q[20:],64) // max 256 bytes
  if err:=send(conn,q);err!=nil{return 0,nil,err}
  h:=make([]byte,32)
  if _,err:=io.ReadFull(conn,h);err!=nil{return 0,nil,err}
  if h[0]!=1{return 0,nil,fmt.Errorf("GetProperty status=%d code=%d",h[0],h[1])}
  extra:=int(binary.LittleEndian.Uint32(h[4:8]))*4
  if extra>4096{return 0,nil,errors.New("property reply too large")}
  b:=make([]byte,extra)
  if _,err:=io.ReadFull(conn,b);err!=nil{return 0,nil,err}
  format:=h[1]
  count:=int(binary.LittleEndian.Uint32(h[16:20]))
  unit:=int(format)/8
  if unit==0{return 0,nil,nil}
  if count*unit>len(b){return 0,nil,errors.New("X11 property truncated")}
  return format,b[:count*unit],nil
 }
 propertyNames:=[]string{
  "_NET_SUPPORTING_WM_CHECK","_NET_CLIENT_LIST","_NET_ACTIVE_WINDOW",
  "_NET_NUMBER_OF_DESKTOPS","_NET_WORKAREA","_NET_SHOWING_DESKTOP",
  "_XROOTPMAP_ID","ESETROOT_PMAP_ID","WM_CLASS","WM_NAME",
  "_NET_WM_NAME","_NET_WM_WINDOW_TYPE","_NET_WM_STATE","WM_STATE",
 }
 atoms:=map[string]uint32{}
 for _,name:=range propertyNames{
  v,e:=intern(name);if e!=nil{return fmt.Errorf("intern %s: %w",name,e)}
  if v!=0{atoms[name]=v}
 }
 dumpProp:=func(win uint32,name string){
  atom:=atoms[name];if atom==0{return}
  format,b,e:=getProperty(win,atom)
  if e!=nil{fmt.Printf("VOID_X11_PROPERTY_ERROR id=0x%x name=%s error=%v\n",win,name,e);return}
  if len(b)==0{return}
  if format==8{
   value:=strings.TrimRight(strings.ReplaceAll(string(b),"\x00","|"),"|")
   if len(value)>135{value=value[:135]}
   fmt.Printf("VOID_X11_PROPERTY id=0x%x name=%s string=%q\n",win,name,value)
  }else if format==32{
   ids:=make([]string,0,len(b)/4)
   for i:=0;i+4<=len(b)&&i<48;i+=4{
    ids=append(ids,fmt.Sprintf("0x%x",binary.LittleEndian.Uint32(b[i:])))
   }
   fmt.Printf("VOID_X11_PROPERTY id=0x%x name=%s format=32 values=%s count=%d\n",
    win,name,strings.Join(ids,","),len(b)/4)
  }
 }
 fmt.Println("VOID_X11_EWMH_ROOT_AUDIT_BEGIN")
 for _,name:=range propertyNames[:8]{dumpProp(root,name)}
 fmt.Println("VOID_X11_EWMH_ROOT_AUDIT_END")
 inspected:=0
 dumpWindow:=func(id uint32,depth int,w,h uint16,state byte){
  if inspected>=24{return}
  inspected++
  fmt.Printf("VOID_X11_WINDOW_IDENTITY id=0x%x depth=%d size=%dx%d map_state=%d\n",
   id,depth,w,h,state)
  for _,name:=range propertyNames[8:]{dumpProp(id,name)}
 }
 // Xfdesktop creates a desktop window only after libxfce4windowing
 // advertises real monitors. XRandR 1.5 GetMonitors is read-only and
 // distinguishes slow Xfce startup from missing Xorg display enumeration.
 monitorProbe:=func()error {
  name:="RANDR"
  q:=make([]byte,8+padded(len(name)));q[0]=98
  binary.LittleEndian.PutUint16(q[2:],uint16(len(q)/4))
  binary.LittleEndian.PutUint16(q[4:],uint16(len(name)))
  copy(q[8:],name)
  if err:=send(conn,q);err!=nil{return err}
  h:=make([]byte,32)
  if _,err:=io.ReadFull(conn,h);err!=nil{return err}
  if h[0]!=1{return fmt.Errorf("QueryExtension failed status=%d",h[0])}
  if h[8]==0 {fmt.Println("VOID_XRANDR_EXTENSION_ABSENT");return nil}
  opcode:=h[9]
  v:=make([]byte,12);v[0]=opcode;v[1]=0
  binary.LittleEndian.PutUint16(v[2:],3)
  binary.LittleEndian.PutUint32(v[4:],1)
  binary.LittleEndian.PutUint32(v[8:],5)
  if err:=send(conn,v);err!=nil{return err}
  if _,err:=io.ReadFull(conn,h);err!=nil{return err}
  if h[0]!=1{return fmt.Errorf("RRQueryVersion failed status=%d code=%d",h[0],h[1])}
  major:=binary.LittleEndian.Uint32(h[8:12])
  minor:=binary.LittleEndian.Uint32(h[12:16])
  fmt.Printf("VOID_XRANDR_PROTOCOL version=%d.%d opcode=%d\n",major,minor,opcode)
  if major<1 || major==1 && minor<5 {
   fmt.Println("VOID_XRANDR_MONITORS_UNSUPPORTED");return nil
  }
  q=make([]byte,12);q[0]=opcode;q[1]=42
  binary.LittleEndian.PutUint16(q[2:],3)
  binary.LittleEndian.PutUint32(q[4:],root)
  q[8]=1 // active monitors only
  if err:=send(conn,q);err!=nil{return err}
  if _,err:=io.ReadFull(conn,h);err!=nil{return err}
  if h[0]!=1{return fmt.Errorf("RRGetMonitors failed status=%d code=%d",h[0],h[1])}
  extra:=int(binary.LittleEndian.Uint32(h[4:8]))*4
  if extra>16384{return fmt.Errorf("RRGetMonitors invalid size %d",extra)}
  b:=make([]byte,extra)
  if _,err:=io.ReadFull(conn,b);err!=nil{return err}
  count:=int(binary.LittleEndian.Uint32(h[12:16]))
  outputs:=int(binary.LittleEndian.Uint32(h[16:20]))
  fmt.Printf("VOID_XRANDR_MONITOR_COUNT active=%d outputs=%d\n",count,outputs)
  off:=0
  for i:=0;i<count&&i<16;i++{
   if off+24>len(b){return fmt.Errorf("RRGetMonitors short monitor record %d",i)}
   mon:=b[off:off+24]
   n:=int(binary.LittleEndian.Uint16(mon[6:8]))
   fmt.Printf("VOID_XRANDR_MONITOR index=%d atom=0x%x primary=%d auto=%d outputs=%d x=%d y=%d width=%d height=%d\n",
    i,binary.LittleEndian.Uint32(mon[0:4]),mon[4],mon[5],n,
    int16(binary.LittleEndian.Uint16(mon[8:10])),
    int16(binary.LittleEndian.Uint16(mon[10:12])),
    binary.LittleEndian.Uint16(mon[12:14]),binary.LittleEndian.Uint16(mon[14:16]))
   off+=24+4*n
  }
  return nil
 }
 if err:=monitorProbe();err!=nil{fmt.Printf("VOID_XRANDR_MONITOR_AUDIT_ERROR %v\n",err)}
 rootState,rootMask,err:=attributes(root)
 if err!=nil{return fmt.Errorf("root attributes: %w",err)}
 fmt.Printf("VOID_X11_ROOT_EVENT_MASK map_state=%d all_events=0x%x substructure_redirect=%d\n",
  rootState,rootMask,(rootMask>>20)&1)
 children,err:=query(root);if err!=nil{return err}
 mapped,viewable:=0,0
 checked:=len(children);if checked>160{checked=160}
 for i:=0;i<checked;i++{
  state,_,e:=attributes(children[i])
  if e!=nil{fmt.Printf("VOID_X11_CHILD_QUERY_ERROR id=0x%x err=%v\n",children[i],e);continue}
  if state!=0{mapped++};if state==2{viewable++}
  if i<48{
   w,h,geoErr:=geometry(children[i])
   if geoErr!=nil {
    fmt.Printf("VOID_X11_CHILD index=%d id=0x%x map_state=%d geometry_error=%v\n",i,children[i],state,geoErr)
   } else {
    fmt.Printf("VOID_X11_CHILD index=%d id=0x%x map_state=%d size=%dx%d\n",i,children[i],state,w,h)
    if w>=160 && h>=20 {dumpWindow(children[i],1,w,h,state)}
   }
  }
 }
 fmt.Printf("VOID_X11_QUERY_TREE_PASS root=0x%x children=%d mapped=%d viewable=%d checked=%d\n",
  root,len(children),mapped,viewable,checked)
 // QueryTree returns only DIRECT children. Xfwm4 reparents real application
 // windows below frame windows; root-child counts are not a GUI-window test.
 // Walk bounded descendants, keep the X11 client read-only, and report
 // genuinely VIEWABLE windows with substantial geometry.
 type pendingWindow struct {id uint32; depth int}
 queue:=make([]pendingWindow,0,len(children))
 for _,id:=range children {queue=append(queue,pendingWindow{id,1})}
 seen:=map[uint32]bool{root:true}
 descendantCount,largeViewable:=0,0
 for len(queue)>0 && descendantCount<120 {
  node:=queue[0];queue=queue[1:]
  if seen[node.id]{continue};seen[node.id]=true
  descendantCount++
  state,_,e:=attributes(node.id)
  if e!=nil {fmt.Printf("VOID_X11_DESCENDANT_ERROR id=0x%x err=%v\n",node.id,e);continue}
  if state==2 {
   w,h,geoErr:=geometry(node.id)
   if geoErr==nil && w>=160 && h>=120 {
    largeViewable++
    fmt.Printf("VOID_X11_LARGE_VIEWABLE_WINDOW id=0x%x depth=%d size=%dx%d\n",node.id,node.depth,w,h)
    dumpWindow(node.id,node.depth,w,h,state)
   }
  }
  if node.depth<5 {
   kids,e:=query(node.id)
   if e!=nil {fmt.Printf("VOID_X11_DESCENDANT_TREE_ERROR id=0x%x err=%v\n",node.id,e);continue}
   for _,id:=range kids {if !seen[id] && len(queue)<256 {queue=append(queue,pendingWindow{id,node.depth+1})}}
  }
 }
 fmt.Printf("VOID_X11_DEEP_WINDOW_TREE_PASS visited=%d large_viewable=%d queued=%d\n",
  descendantCount,largeViewable,len(queue))
 return nil
}
func main(){if err:=run();err!=nil{fmt.Fprintln(os.Stderr,"VOID_X11_QUERY_TREE_ERROR:",err);os.Exit(1)}}
