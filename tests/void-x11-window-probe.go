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

func watchRootEvents(conn net.Conn, root uint32) error {
 // This diagnostic subscribes to the root window's SubstructureNotify
 // and PropertyChange events. It never grabs input, redirects subwindows,
 // changes an Xfce window, or sends polling requests to the X server.
 // SubstructureRedirect (exclusive WM ownership) is intentionally NOT set.
 const substructureNotify uint32 = 1 << 19
 const propertyChange uint32 = 1 << 22
 const cwEventMask uint32 = 1 << 11
 const structureNotify uint32 = 1 << 17
 request := make([]byte, 16)
 request[0] = 2 // ChangeWindowAttributes
 binary.LittleEndian.PutUint16(request[2:], 4)
 binary.LittleEndian.PutUint32(request[4:], root)
 binary.LittleEndian.PutUint32(request[8:], cwEventMask)
 binary.LittleEndian.PutUint32(request[12:], substructureNotify|propertyChange)
 if err := send(conn, request); err != nil { return err }
 start := time.Now()
 if err := conn.SetDeadline(start.Add(780*time.Second)); err != nil { return err }
 fmt.Printf("VOID_X11_EVENT_TRACE_ATTACHED root=0x%x masks=substructure-notify,property-change\n", root)
 event := make([]byte, 32)
 tracked := map[uint32]bool{}
 subscribed := map[uint32]bool{}
 // Root SubstructureNotify stops covering a child after the WM reparents
 // it into a frame. StructureNotify on THAT window follows it across
 // reparenting; it is nonexclusive and does not interfere with xfwm4.
 follow := func(window uint32) error {
  if subscribed[window] || len(subscribed) >= 24 { return nil }
  q := make([]byte, 16)
  q[0] = 2 // ChangeWindowAttributes, event-mask only
  binary.LittleEndian.PutUint16(q[2:], 4)
  binary.LittleEndian.PutUint32(q[4:], window)
  binary.LittleEndian.PutUint32(q[8:], cwEventMask)
  binary.LittleEndian.PutUint32(q[12:], structureNotify|propertyChange)
  if err := send(conn,q); err != nil { return err }
  subscribed[window] = true
  fmt.Printf("VOID_X11_EVENT_FOLLOW window=0x%x structure-notify=1\n",window)
  return nil
 }
 printed := 0
 propertyPrinted := 0
 for total := 0; total < 1600 && printed < 180; total++ {
  if _, err := io.ReadFull(conn, event); err != nil {
   fmt.Printf("VOID_X11_EVENT_TRACE_FINISHED processed=%d printed=%d err=%v\n", total, printed, err)
   return nil // best-effort diagnosis; cannot grant the Xfce desktop PASS
  }
  code := event[0] & 0x7f
  elapsed := time.Since(start).Milliseconds()
  switch code {
  case 0:
   fmt.Printf("VOID_X11_EVENT_ERROR elapsed_ms=%d code=%d major=%d minor=%d\n", elapsed, event[1], event[10], binary.LittleEndian.Uint16(event[8:10]))
   // A tracked client may destroy its own window between CreateNotify and
   // the follow request; X11 BadWindow is a benign race for this probe.
   if event[1] == 3 && event[10] == 2 { continue }
   return fmt.Errorf("X11 event subscription rejected")
  case 16: // CreateNotify: event-parent at 4, new window at 8
   id := binary.LittleEndian.Uint32(event[8:12])
   width := binary.LittleEndian.Uint16(event[16:18])
   height := binary.LittleEndian.Uint16(event[18:20])
   tracked[id] = width >= 120 && height >= 20
   if tracked[id] {
    fmt.Printf("VOID_X11_EVENT_CREATE elapsed_ms=%d window=0x%x width=%d height=%d\n", elapsed, id, width, height)
    // Attach to all substantial desktop candidates, not only the root
    // parent; a later MapNotify under a WM frame remains observable.
    if err := follow(id); err != nil { return err }
    printed++
   }
  case 17,18,19,21,22: // Destroy, Unmap, Map, Reparent, Configure
   id := binary.LittleEndian.Uint32(event[8:12])
   if tracked[id] || code == 19 {
    label := map[byte]string{17:"destroy",18:"unmap",19:"map",21:"reparent",22:"configure"}[code]
    fmt.Printf("VOID_X11_EVENT_WINDOW elapsed_ms=%d event=%s window=0x%x tracked=%t receiver=0x%x parent=0x%x\n", elapsed, label, id, tracked[id],binary.LittleEndian.Uint32(event[4:8]),binary.LittleEndian.Uint32(event[12:16]))
    printed++
   }
   if code == 17 { delete(tracked,id) }
  case 28: // PropertyNotify: root properties are useful EWMH milestones
   id := binary.LittleEndian.Uint32(event[4:8])
   if id == root && propertyPrinted < 35 {
    atom := binary.LittleEndian.Uint32(event[8:12])
    fmt.Printf("VOID_X11_EVENT_ROOT_PROPERTY elapsed_ms=%d atom=%d x11_time=%d state=%d\n", elapsed, atom, binary.LittleEndian.Uint32(event[12:16]), event[16])
    propertyPrinted++
    printed++
   }
  }
 }
 fmt.Printf("VOID_X11_EVENT_TRACE_LIMIT reached=1 printed=%d\n", printed)
 return nil
}

// Only a complete single item of the expected X11 type is evidence.
func backdropScalar(r []byte, typ uint32) (uint32, error) {
	if len(r) < 32 {
		return 0, errors.New("short backdrop GetProperty reply")
	}
	le := binary.LittleEndian
	actual, after, count := le.Uint32(r[8:12]), le.Uint32(r[12:16]), le.Uint32(r[16:20])
	switch {
	case actual == 0 && after == 0 && count == 0 && r[1] == 0 && len(r) == 32:
		return 0, nil
	case actual == typ && after == 0 && count == 1 && r[1] == 32 && len(r) == 36:
		return le.Uint32(r[32:36]), nil
	default:
		return 0, fmt.Errorf("invalid backdrop property type=%d format=%d items=%d bytes_after=%d", actual, r[1], count, after)
	}
}

// wmStage is a read-only snapshot. It doesn't select events, create windows,
// change X properties, or acquire a compositing overlay.
func wmStage(conn net.Conn, root uint32) error {
	return rootStage(conn, root, wmTreeProbe)
}

type rootProbeMode int

const (
	wmTreeProbe rootProbeMode = iota
	wmSummaryProbe
	backdropProbe
)

func rootStage(conn net.Conn, root uint32, mode rootProbeMode) error {
	le := binary.LittleEndian
	vanished := errors.New("X11 window disappeared")
	var seq uint16
	round := func(q []byte, label string) ([]byte, error) {
		le.PutUint16(q[2:4], uint16(len(q)/4))
		seq++
		if err := send(conn, q); err != nil {
			return nil, fmt.Errorf("%s write: %w", label, err)
		}
		h := make([]byte, 32)
		if _, err := io.ReadFull(conn, h); err != nil {
			return nil, fmt.Errorf("%s read: %w", label, err)
		}
		if got := le.Uint16(h[2:4]); got != seq {
			return nil, fmt.Errorf("%s X11 sequence=%d expected=%d", label, got, seq)
		}
		if h[0] == 0 {
			if h[1] == 3 || h[1] == 9 {
				return nil, fmt.Errorf("%s: %w", label, vanished)
			}
			return nil, fmt.Errorf("%s X11 error=%d major=%d minor=%d", label, h[1], h[10], le.Uint16(h[8:10]))
		}
		if h[0] != 1 {
			return nil, fmt.Errorf("%s unexpected X11 response=%d", label, h[0])
		}
		words := le.Uint32(h[4:8])
		if words > 2048 {
			return nil, fmt.Errorf("%s oversized X11 reply", label)
		}
		r := append(h, make([]byte, int(words)*4)...)
		if _, err := io.ReadFull(conn, r[32:]); err != nil {
			return nil, fmt.Errorf("%s payload: %w", label, err)
		}
		return r, nil
	}
	atom := func(name string) (uint32, error) {
		q := make([]byte, 8+padded(len(name)))
		q[0], q[1] = 16, 1 // InternAtom(only_if_exists)
		le.PutUint16(q[4:6], uint16(len(name)))
		copy(q[8:], name)
		r, err := round(q, name)
		if err != nil {
			return 0, err
		}
		if len(r) != 32 {
			return 0, fmt.Errorf("%s invalid InternAtom reply length", name)
		}
		return le.Uint32(r[8:12]), nil
	}
	byID := func(op byte, id uint32, label string) ([]byte, error) {
		q := make([]byte, 8)
		q[0] = op
		le.PutUint32(q[4:8], id)
		return round(q, label)
	}
	owner := func(name string) (uint32, error) {
		id, err := atom(name)
		if err != nil || id == 0 {
			return 0, err
		}
		r, err := byID(23, id, name) // GetSelectionOwner
		if err != nil {
			return 0, err
		}
		if len(r) != 32 {
			return 0, fmt.Errorf("%s invalid GetSelectionOwner reply length", name)
		}
		return le.Uint32(r[8:12]), nil
	}
	if mode == backdropProbe {
		scalar := func(name string, typ uint32) (uint32, error) {
			id, err := atom(name)
			if err != nil || id == 0 {
				return 0, err
			}
			q := make([]byte, 24)
			q[0] = 20 // GetProperty; leave the root property in place.
			le.PutUint32(q[4:8], root)
			le.PutUint32(q[8:12], id)
			le.PutUint32(q[12:16], typ)
			le.PutUint32(q[20:24], 1)
			r, err := round(q, name)
			if err != nil {
				return 0, err
			}
			return backdropScalar(r, typ)
		}
		common, err := owner("_NET_DESKTOP_MANAGER_S0")
		if err != nil {
			return err
		}
		xfce, err := owner("XFDESKTOP_SELECTION_0")
		if err != nil {
			return err
		}
		desktop, err := scalar("XFCE_DESKTOP_WINDOW", 33) // WINDOW
		if err != nil {
			return err
		}
		pixmap, err := scalar("_XROOTPMAP_ID", 20) // PIXMAP
		if err != nil {
			return err
		}
		mapState := "absent"
		if desktop != 0 {
			attrs, err := byID(3, desktop, "desktop GetWindowAttributes")
			if errors.Is(err, vanished) {
				mapState = "vanished"
			} else if err != nil {
				return err
			} else if len(attrs) != 44 || attrs[26] > 2 {
				return errors.New("invalid desktop GetWindowAttributes reply")
			} else {
				mapState = [...]string{"unmapped", "unviewable", "viewable"}[attrs[26]]
			}
		}
		fmt.Printf("VOID_X11_BACKDROP_STAGE root=0x%x desktop_manager=0x%x xfdesktop_selection=0x%x desktop=0x%x map=%s root_pixmap=0x%x\n",
			root, common, xfce, desktop, mapState, pixmap)
		return nil
	}
	check := func(w, prop uint32) (uint32, error) {
		if prop == 0 {
			return 0, nil
		}
		q := make([]byte, 24)
		q[0] = 20 // GetProperty(delete=false)
		le.PutUint32(q[4:8], w)
		le.PutUint32(q[8:12], prop)
		le.PutUint32(q[12:16], 33) // WINDOW
		le.PutUint32(q[20:24], 1)
		r, err := round(q, "_NET_SUPPORTING_WM_CHECK")
		if err != nil {
			return 0, err
		}
		typ, n := le.Uint32(r[8:12]), le.Uint32(r[16:20])
		if typ == 0 && r[1] == 0 && n == 0 && len(r) == 32 {
			return 0, nil
		}
		if typ != 33 || r[1] != 32 || n != 1 || len(r) != 36 || le.Uint32(r[12:16]) != 0 {
			return 0, fmt.Errorf("invalid EWMH reply type=%d format=%d items=%d", typ, r[1], n)
		}
		return le.Uint32(r[32:36]), nil
	}
	wm, err := owner("WM_S0")
	if err != nil {
		return err
	}
	cm, err := owner("_NET_WM_CM_S0")
	if err != nil {
		return err
	}
	prop, err := atom("_NET_SUPPORTING_WM_CHECK")
	if err != nil {
		return err
	}
	wmCheck, err := check(root, prop)
	if err != nil {
		return err
	}
	var wmCheckSelf uint32
	if wmCheck != 0 {
		wmCheckSelf, err = check(wmCheck, prop)
		if err != nil && !errors.Is(err, vanished) {
			return err
		}
	}
	fmt.Printf("VOID_X11_WM_STAGE root=0x%x wm_owner=0x%x cm_owner=0x%x wm_check=0x%x wm_check_self=0x%x\n", root, wm, cm, wmCheck, wmCheckSelf)
	// WM_S0 is acquired before xfwm4 requests SubstructureRedirect.
	// Read the aggregate root mask, not this observer's own mask; this
	// request does not subscribe to events or attempt to manage the root.
	rootAttr, err := byID(3, root, "root GetWindowAttributes")
	if err != nil {
		return err
	}
	if len(rootAttr) != 44 || rootAttr[26] > 2 {
		return errors.New("invalid root GetWindowAttributes reply")
	}
	allEvents := le.Uint32(rootAttr[32:36])
	fmt.Printf("VOID_X11_WM_ROOT_EVENTS all=0x%x substructure_redirect=%t\n", allEvents, allEvents&(1<<20) != 0)
	// Xfwm4 sets these cardinals during settings initialization, before
	// publishing EWMH readiness. Read just the first workspace rectangle
	// (and its remaining byte count), never the whole property.
	cardinal := func(name string, max uint32) ([]uint32, uint32, error) {
		id, err := atom(name)
		if err != nil || id == 0 {
			return nil, 0, err
		}
		q := make([]byte, 24)
		q[0] = 20 // GetProperty without deleting
		le.PutUint32(q[4:8], root)
		le.PutUint32(q[8:12], id)
		le.PutUint32(q[12:16], 6) // CARDINAL
		le.PutUint32(q[20:24], max)
		r, err := round(q, name)
		if err != nil {
			return nil, 0, err
		}
		typ, n := le.Uint32(r[8:12]), le.Uint32(r[16:20])
		if typ == 0 && r[1] == 0 && n == 0 && len(r) == 32 {
			return nil, 0, nil
		}
		if typ != 6 || r[1] != 32 || n > max || len(r) != 32+int(n)*4 {
			return nil, 0, fmt.Errorf("%s invalid CARDINAL reply", name)
		}
		values := make([]uint32, n)
		for i := range values {
			values[i] = le.Uint32(r[32+i*4:])
		}
		return values, le.Uint32(r[12:16]), nil
	}
	desktops, desktopTail, err := cardinal("_NET_NUMBER_OF_DESKTOPS", 1)
	if err != nil {
		return err
	}
	workArea, workAreaTail, err := cardinal("_NET_WORKAREA", 4)
	if err != nil {
		return err
	}
	fmt.Printf("VOID_X11_WM_SETTINGS desktops=%v desktops_tail_bytes=%d first_workarea=%v workarea_tail_bytes=%d\n",
		desktops, desktopTail, workArea, workAreaTail)
	if mode == wmSummaryProbe {
		// Finish with the authoritative root properties. On ARM TCG the
		// serialized child walk can exhaust the entire next X11 sample
		// budget, even with both selection replies already in the log.
		// Give the host a complete marker it can place BEFORE/AFTER the
		// native KMS-image command records in the same guest serial log.
		fmt.Printf("VOID_X11_WM_STAGE_SUMMARY_END requests=%d\n", seq)
		return nil
	}
	r, err := byID(15, root, "QueryTree")
	if err != nil {
		return err
	}
	n := int(le.Uint16(r[16:18]))
	if len(r) != 32+4*n {
		return errors.New("invalid wm stage QueryTree reply length")
	}
	first := n - 24 // Topmost subset; never walk the entire tree.
	if first < 0 {
		first = 0
	}
	for i := first; i < n; i++ {
		w := le.Uint32(r[32+4*i : 36+4*i])
		geo, err := byID(14, w, "GetGeometry")
		if errors.Is(err, vanished) {
			continue
		}
		if err != nil {
			return err
		}
		if len(geo) != 32 {
			return errors.New("invalid wm stage GetGeometry reply length")
		}
		width, height := le.Uint16(geo[16:18]), le.Uint16(geo[18:20])
		if width < 300 || height < 20 {
			continue
		}
		attr, err := byID(3, w, "GetWindowAttributes")
		if errors.Is(err, vanished) {
			continue
		}
		if err != nil {
			return err
		}
		if len(attr) != 44 || attr[26] > 2 {
			return errors.New("invalid wm stage GetWindowAttributes reply")
		}
		fmt.Printf("VOID_X11_WM_CHILD id=0x%x size=%dx%d map_state=%d override_redirect=%d\n", w, width, height, attr[26], attr[27])
	}
	fmt.Printf("VOID_X11_WM_STAGE_END children=%d examined=%d\n", n, n-first)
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
 if len(os.Args)>1 && os.Args[1]=="--watch" { return watchRootEvents(conn,root) }
 if len(os.Args)>1 && os.Args[1]=="--wm-stage" { return wmStage(conn,root) }
 if len(os.Args)>1 && os.Args[1]=="--wm-stage-summary" { return rootStage(conn,root,wmSummaryProbe) }
 if len(os.Args)>1 && os.Args[1]=="--backdrop-stage" { return rootStage(conn,root,backdropProbe) }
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
