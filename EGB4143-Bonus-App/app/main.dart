// =====================================================================================
//  EGB 4143 RTES Project - BONUS: custom mobile app for the Smart Environmental Logger
//  Mario Anak Jablis (22007680)
//
//  Data path:  XIAO ESP32-C3 --MQTT--> ESP RainMaker cloud --HTTPS REST--> this app
//
//  Paste this file over lib/main.dart of a new Flutter project, then run:
//      flutter pub add http shared_preferences
//
//  REST endpoints used (https://api.rainmaker.espressif.com/v1):
//      POST /login2                      email + password  -> accesstoken / refreshtoken
//      GET  /user/nodes?node_details=true list nodes (config, status, params)
//      GET  /user/nodes/params?node_id=   latest parameter values (polled every 5 s)
//      GET  /user/nodes/status?node_id=   online / offline
//      PUT  /user/nodes/params?node_id=   control: {"Light":{"Power":true}} etc.
// =====================================================================================
import 'dart:async';
import 'dart:convert';
import 'dart:math' as math;

import 'package:flutter/material.dart';
import 'package:http/http.dart' as http;
import 'package:shared_preferences/shared_preferences.dart';

const String kApiBase = 'https://api.rainmaker.espressif.com/v1';
const Duration kPollEvery = Duration(seconds: 5);
const Duration kTimeout = Duration(seconds: 15);

// Colours (match the web report)
const Color kBg = Color(0xFF070B16);
const Color kCard = Color(0xFF111A2E);
const Color kLine = Color(0x1FFFFFFF);
const Color kBlue = Color(0xFF3B82F6);
const Color kSky = Color(0xFF60A5FA);
const Color kCyan = Color(0xFF22D3EE);
const Color kRed = Color(0xFFEF4444);
const Color kGreen = Color(0xFF22C55E);
const Color kMuted = Color(0xFF94A3B8);

void main() => runApp(const EnvLoggerApp());

class EnvLoggerApp extends StatelessWidget {
  const EnvLoggerApp({super.key});

  @override
  Widget build(BuildContext context) {
    return MaterialApp(
      title: 'EGB4143 Env Logger',
      debugShowCheckedModeBanner: false,
      theme: ThemeData(
        useMaterial3: true,
        brightness: Brightness.dark,
        colorScheme: ColorScheme.fromSeed(seedColor: kBlue, brightness: Brightness.dark),
        scaffoldBackgroundColor: kBg,
      ),
      home: const LoginPage(),
    );
  }
}

// =====================================================================================
//  RainMaker REST client
// =====================================================================================
class ApiException implements Exception {
  final String message;
  final int? code;
  ApiException(this.message, [this.code]);
  @override
  String toString() => message;
}

class RainMakerApi {
  String? _access;
  String? _refresh;
  String? _user;

  Map<String, dynamic> _decode(http.Response r) {
    try {
      final d = jsonDecode(r.body);
      if (d is Map<String, dynamic>) return d;
      return {'data': d};
    } catch (_) {
      return {};
    }
  }

  Future<void> login(String email, String password) async {
    final r = await http
        .post(Uri.parse('$kApiBase/login2'),
            headers: {'Content-Type': 'application/json'},
            body: jsonEncode({'user_name': email, 'password': password}))
        .timeout(kTimeout);
    final j = _decode(r);
    if (r.statusCode != 200 || j['accesstoken'] == null) {
      throw ApiException(j['description']?.toString() ?? 'Login failed (HTTP ${r.statusCode})', r.statusCode);
    }
    _access = j['accesstoken'] as String;
    _refresh = j['refreshtoken'] as String?;
    _user = email;
  }

  /// Access tokens expire after about an hour; get a new one with the refresh token.
  Future<void> _renew() async {
    if (_refresh == null || _user == null) throw ApiException('Session expired - please log in again', 401);
    final r = await http
        .post(Uri.parse('$kApiBase/login2'),
            headers: {'Content-Type': 'application/json'},
            body: jsonEncode({'user_name': _user, 'refreshtoken': _refresh}))
        .timeout(kTimeout);
    final j = _decode(r);
    if (r.statusCode != 200 || j['accesstoken'] == null) {
      throw ApiException('Session expired - please log in again', 401);
    }
    _access = j['accesstoken'] as String;
  }

  Future<Map<String, dynamic>> _call(String method, String path,
      {Map<String, String>? query, Object? body, bool retried = false}) async {
    final uri = Uri.parse('$kApiBase/$path').replace(queryParameters: query);
    final headers = {'Authorization': _access ?? '', 'Content-Type': 'application/json'};
    final http.Response r;
    if (method == 'PUT') {
      r = await http.put(uri, headers: headers, body: jsonEncode(body)).timeout(kTimeout);
    } else {
      r = await http.get(uri, headers: headers).timeout(kTimeout);
    }
    if (r.statusCode == 401 && !retried) {
      await _renew();
      return _call(method, path, query: query, body: body, retried: true);
    }
    final j = _decode(r);
    if (r.statusCode >= 300) {
      throw ApiException(j['description']?.toString() ?? 'HTTP ${r.statusCode}', r.statusCode);
    }
    return j;
  }

  Future<List<Map<String, dynamic>>> nodes() async {
    final j = await _call('GET', 'user/nodes', query: {'node_details': 'true'});
    final list = (j['node_details'] as List?) ?? const [];
    return list.whereType<Map<String, dynamic>>().toList();
  }

  Future<Map<String, dynamic>> params(String nodeId) =>
      _call('GET', 'user/nodes/params', query: {'node_id': nodeId});

  Future<bool> isOnline(String nodeId) async {
    final j = await _call('GET', 'user/nodes/status', query: {'node_id': nodeId});
    final c = j['connectivity'];
    return c is Map && c['connected'] == true;
  }

  Future<void> setParams(String nodeId, Map<String, dynamic> payload) async {
    await _call('PUT', 'user/nodes/params', query: {'node_id': nodeId}, body: payload);
  }
}

// =====================================================================================
//  Small UI helpers
// =====================================================================================
class Glass extends StatelessWidget {
  final Widget child;
  final EdgeInsets padding;
  final Gradient? gradient;
  final Color? border;
  const Glass({super.key, required this.child, this.padding = const EdgeInsets.all(16), this.gradient, this.border});

  @override
  Widget build(BuildContext context) {
    return Container(
      margin: const EdgeInsets.only(bottom: 14),
      padding: padding,
      decoration: BoxDecoration(
        color: gradient == null ? kCard : null,
        gradient: gradient,
        borderRadius: BorderRadius.circular(20),
        border: Border.all(color: border ?? kLine),
      ),
      child: child,
    );
  }
}

class SectionTitle extends StatelessWidget {
  final String text;
  const SectionTitle(this.text, {super.key});
  @override
  Widget build(BuildContext context) => Padding(
        padding: const EdgeInsets.only(bottom: 10),
        child: Text(text.toUpperCase(),
            style: const TextStyle(fontSize: 12, fontWeight: FontWeight.w700, letterSpacing: 1.1, color: kCyan)),
      );
}

class Pill extends StatelessWidget {
  final String text;
  final Color color;
  const Pill(this.text, this.color, {super.key});
  @override
  Widget build(BuildContext context) => Container(
        padding: const EdgeInsets.symmetric(horizontal: 12, vertical: 5),
        decoration: BoxDecoration(
          color: color.withAlpha(40),
          borderRadius: BorderRadius.circular(99),
          border: Border.all(color: color.withAlpha(120)),
        ),
        child: Text(text, style: TextStyle(color: color, fontWeight: FontWeight.w700, fontSize: 13)),
      );
}

// =====================================================================================
//  Login page
// =====================================================================================
class LoginPage extends StatefulWidget {
  const LoginPage({super.key});
  @override
  State<LoginPage> createState() => _LoginPageState();
}

class _LoginPageState extends State<LoginPage> {
  final _email = TextEditingController();
  final _pass = TextEditingController();
  final _api = RainMakerApi();
  bool _busy = false;
  bool _hide = true;
  String? _error;

  @override
  void initState() {
    super.initState();
    SharedPreferences.getInstance().then((p) {
      final saved = p.getString('email');
      if (saved != null && mounted) setState(() => _email.text = saved);
    });
  }

  @override
  void dispose() {
    _email.dispose();
    _pass.dispose();
    super.dispose();
  }

  Future<void> _login() async {
    final email = _email.text.trim();
    if (email.isEmpty || _pass.text.isEmpty) {
      setState(() => _error = 'Enter your RainMaker email and password');
      return;
    }
    setState(() {
      _busy = true;
      _error = null;
    });
    try {
      await _api.login(email, _pass.text);
      (await SharedPreferences.getInstance()).setString('email', email);
      final nodes = await _api.nodes();
      if (!mounted) return;
      if (nodes.isEmpty) {
        setState(() => _error = 'No devices on this account yet. Add the board with the ESP RainMaker app first.');
        return;
      }
      // Prefer the node that has the "Room" device from our firmware
      Map<String, dynamic> node = nodes.first;
      for (final n in nodes) {
        final devs = (n['config']?['devices'] as List?) ?? const [];
        if (devs.any((d) => d is Map && d['name'] == 'Room')) {
          node = n;
          break;
        }
      }
      Navigator.of(context).pushReplacement(MaterialPageRoute(
        builder: (_) => DevicePage(api: _api, node: node, allNodes: nodes),
      ));
    } on TimeoutException {
      setState(() => _error = 'No response from RainMaker - check your internet connection');
    } catch (e) {
      setState(() => _error = e.toString());
    } finally {
      if (mounted) setState(() => _busy = false);
    }
  }

  @override
  Widget build(BuildContext context) {
    return Scaffold(
      body: Container(
        decoration: const BoxDecoration(
          gradient: RadialGradient(center: Alignment(0.6, -0.8), radius: 1.3, colors: [Color(0xFF1E3A8A), kBg]),
        ),
        child: SafeArea(
          child: Center(
            child: SingleChildScrollView(
              padding: const EdgeInsets.all(24),
              child: ConstrainedBox(
                constraints: const BoxConstraints(maxWidth: 420),
                child: Column(
                  crossAxisAlignment: CrossAxisAlignment.stretch,
                  children: [
                    const Icon(Icons.thermostat_rounded, size: 56, color: kCyan),
                    const SizedBox(height: 12),
                    const Text('Env Logger',
                        textAlign: TextAlign.center,
                        style: TextStyle(fontSize: 32, fontWeight: FontWeight.w800, letterSpacing: -0.5)),
                    const SizedBox(height: 4),
                    const Text('EGB 4143 · Smart Environmental Data Logger',
                        textAlign: TextAlign.center, style: TextStyle(color: kMuted)),
                    const SizedBox(height: 28),
                    Glass(
                      padding: const EdgeInsets.all(20),
                      child: Column(
                        crossAxisAlignment: CrossAxisAlignment.stretch,
                        children: [
                          const Text('Sign in with your ESP RainMaker account',
                              style: TextStyle(fontWeight: FontWeight.w600)),
                          const SizedBox(height: 16),
                          TextField(
                            controller: _email,
                            keyboardType: TextInputType.emailAddress,
                            autocorrect: false,
                            decoration: const InputDecoration(
                                labelText: 'Email', prefixIcon: Icon(Icons.mail_outline), border: OutlineInputBorder()),
                          ),
                          const SizedBox(height: 12),
                          TextField(
                            controller: _pass,
                            obscureText: _hide,
                            onSubmitted: (_) => _login(),
                            decoration: InputDecoration(
                              labelText: 'Password',
                              prefixIcon: const Icon(Icons.lock_outline),
                              border: const OutlineInputBorder(),
                              suffixIcon: IconButton(
                                icon: Icon(_hide ? Icons.visibility : Icons.visibility_off),
                                onPressed: () => setState(() => _hide = !_hide),
                              ),
                            ),
                          ),
                          if (_error != null) ...[
                            const SizedBox(height: 12),
                            Text(_error!, style: const TextStyle(color: kRed)),
                          ],
                          const SizedBox(height: 18),
                          FilledButton(
                            onPressed: _busy ? null : _login,
                            style: FilledButton.styleFrom(
                                padding: const EdgeInsets.symmetric(vertical: 16),
                                shape: RoundedRectangleBorder(borderRadius: BorderRadius.circular(14))),
                            child: _busy
                                ? const SizedBox(width: 22, height: 22, child: CircularProgressIndicator(strokeWidth: 2.5))
                                : const Text('Sign in', style: TextStyle(fontSize: 16, fontWeight: FontWeight.w700)),
                          ),
                        ],
                      ),
                    ),
                    const Text(
                      'Device → MQTT → RainMaker cloud → HTTPS REST → this app',
                      textAlign: TextAlign.center,
                      style: TextStyle(color: kMuted, fontSize: 12),
                    ),
                  ],
                ),
              ),
            ),
          ),
        ),
      ),
    );
  }
}

// =====================================================================================
//  Device dashboard
// =====================================================================================
class DevicePage extends StatefulWidget {
  final RainMakerApi api;
  final Map<String, dynamic> node;
  final List<Map<String, dynamic>> allNodes;
  const DevicePage({super.key, required this.api, required this.node, required this.allNodes});
  @override
  State<DevicePage> createState() => _DevicePageState();
}

class _DevicePageState extends State<DevicePage> {
  late Map<String, dynamic> _node;
  Map<String, dynamic> _p = {};
  bool? _online;
  DateTime? _updated;
  String? _error;
  bool _polling = false;
  Timer? _timer;
  String _lastStatus = '';
  final List<double> _tHist = [];
  final List<double> _hHist = [];
  final List<String> _alerts = [];
  double? _dragTl, _dragHl;

  String get _id => _node['id'] as String;
  String get _name => (_node['config']?['info']?['name'] as String?) ?? 'My device';
  String get _fw => (_node['config']?['info']?['fw_version'] as String?) ?? '-';

  @override
  void initState() {
    super.initState();
    _node = widget.node;
    final initial = _node['params'];
    if (initial is Map<String, dynamic>) _p = initial;
    _poll();
    _timer = Timer.periodic(kPollEvery, (_) => _poll());
  }

  @override
  void dispose() {
    _timer?.cancel();
    super.dispose();
  }

  // ---- helpers to read RainMaker params -------------------------------------------
  dynamic _v(String device, String param) {
    final d = _p[device];
    return d is Map ? d[param] : null;
  }

  double? _num(String device, String param) => (_v(device, param) as num?)?.toDouble();
  bool _bool(String device, String param) => _v(device, param) == true;

  // ---- polling ----------------------------------------------------------------------
  Future<void> _poll() async {
    if (_polling) return;
    _polling = true;
    try {
      final p = await widget.api.params(_id);
      bool? on;
      try {
        on = await widget.api.isOnline(_id);
      } catch (_) {
        on = null;
      }
      if (!mounted) return;
      setState(() {
        _p = p;
        _online = on;
        _updated = DateTime.now();
        _error = null;
        final t = _num('Room', 'Temperature');
        final h = _num('Room', 'Humidity');
        if (t != null) _push(_tHist, t);
        if (h != null) _push(_hHist, h);
      });
      _checkAlert();
    } on ApiException catch (e) {
      if (!mounted) return;
      if (e.code == 401) {
        _logout(message: e.message);
        return;
      }
      setState(() => _error = e.message);
    } on TimeoutException {
      if (mounted) setState(() => _error = 'No response from RainMaker - retrying');
    } catch (e) {
      if (mounted) setState(() => _error = e.toString());
    } finally {
      _polling = false;
    }
  }

  void _push(List<double> list, double v) {
    list.add(v);
    if (list.length > 60) list.removeAt(0);
  }

  void _checkAlert() {
    final status = (_v('Room', 'Status') as String?) ?? '';
    if (status == _lastStatus) return;
    final was = _lastStatus;
    _lastStatus = status;
    final t = _num('Room', 'Temperature');
    final h = _num('Room', 'Humidity');
    String? msg;
    if (status.startsWith('HIGH TEMP')) {
      msg = 'Warning! High Temperature Detected: ${t?.toStringAsFixed(1) ?? '?'}°C';
    } else if (status.startsWith('HIGH HUMIDITY')) {
      msg = 'Warning! High Humidity Detected: ${h?.toStringAsFixed(0) ?? '?'}%';
    } else if (status.startsWith('SENSOR FAULT')) {
      msg = 'Sensor fault: DHT11 not responding';
    } else if (status == 'Normal' && (was.startsWith('HIGH') || was.startsWith('SENSOR'))) {
      msg = 'Back to normal';
    }
    if (msg == null || !mounted) return;
    final alarm = !msg.startsWith('Back');
    setState(() => _alerts.insert(0, '${_hhmm(DateTime.now())}  $msg'));
    ScaffoldMessenger.of(context).showSnackBar(SnackBar(
      backgroundColor: alarm ? const Color(0xFFB91C1C) : const Color(0xFF15803D),
      behavior: SnackBarBehavior.floating,
      content: Text(msg, style: const TextStyle(fontWeight: FontWeight.w600, color: Colors.white)),
    ));
  }

  String _hhmm(DateTime d) =>
      '${d.hour.toString().padLeft(2, '0')}:${d.minute.toString().padLeft(2, '0')}:${d.second.toString().padLeft(2, '0')}';

  // ---- control (HTTP PUT) -------------------------------------------------------------
  Future<void> _set(String device, String param, dynamic value) async {
    final old = _v(device, param);
    setState(() {
      final d = Map<String, dynamic>.from((_p[device] as Map?) ?? {});
      d[param] = value;
      _p = Map<String, dynamic>.from(_p)..[device] = d;
    });
    try {
      await widget.api.setParams(_id, {
        device: {param: value}
      });
    } catch (e) {
      if (!mounted) return;
      setState(() {
        final d = Map<String, dynamic>.from((_p[device] as Map?) ?? {});
        d[param] = old;
        _p = Map<String, dynamic>.from(_p)..[device] = d;
      });
      ScaffoldMessenger.of(context).showSnackBar(SnackBar(content: Text('Could not update $device: $e')));
    }
  }

  Future<void> _logout({String? message}) async {
    _timer?.cancel();
    if (!mounted) return;
    final messenger = ScaffoldMessenger.of(context);
    Navigator.of(context).pushReplacement(MaterialPageRoute(builder: (_) => const LoginPage()));
    if (message != null) {
      messenger.showSnackBar(SnackBar(content: Text(message)));
    }
  }

  void _pickNode() {
    showModalBottomSheet(
      context: context,
      backgroundColor: kCard,
      builder: (_) => ListView(
        shrinkWrap: true,
        children: [
          for (final n in widget.allNodes)
            ListTile(
              leading: const Icon(Icons.memory),
              title: Text((n['config']?['info']?['name'] as String?) ?? 'Node'),
              subtitle: Text(n['id'] as String),
              onTap: () {
                Navigator.pop(context);
                setState(() {
                  _node = n;
                  _p = (n['params'] as Map<String, dynamic>?) ?? {};
                  _tHist.clear();
                  _hHist.clear();
                  _lastStatus = '';
                });
                _poll();
              },
            ),
        ],
      ),
    );
  }

  // ---- UI -------------------------------------------------------------------------------
  @override
  Widget build(BuildContext context) {
    final t = _num('Room', 'Temperature');
    final h = _num('Room', 'Humidity');
    final status = (_v('Room', 'Status') as String?) ?? '—';
    final alarm = status.startsWith('HIGH') || status.startsWith('SENSOR');
    final tl = _dragTl ?? _num('Room', 'Temp Limit') ?? 35;
    final hl = _dragHl ?? _num('Room', 'Humidity Limit') ?? 85;

    return Scaffold(
      appBar: AppBar(
        backgroundColor: kBg,
        title: Column(
          crossAxisAlignment: CrossAxisAlignment.start,
          children: [
            Text(_name, style: const TextStyle(fontWeight: FontWeight.w700)),
            Text('fw $_fw', style: const TextStyle(fontSize: 12, color: kMuted)),
          ],
        ),
        actions: [
          if (widget.allNodes.length > 1)
            IconButton(tooltip: 'Switch device', icon: const Icon(Icons.swap_horiz), onPressed: _pickNode),
          IconButton(tooltip: 'Refresh', icon: const Icon(Icons.refresh), onPressed: _poll),
          IconButton(tooltip: 'Log out', icon: const Icon(Icons.logout), onPressed: () => _logout()),
        ],
      ),
      body: RefreshIndicator(
        onRefresh: _poll,
        child: ListView(
          padding: const EdgeInsets.fromLTRB(16, 8, 16, 24),
          children: [
            // ---- status row
            Row(children: [
              Pill(_online == null ? 'Checking…' : (_online! ? 'Online' : 'Offline'),
                  _online == null ? kMuted : (_online! ? kGreen : kRed)),
              const SizedBox(width: 8),
              Pill(alarm ? 'ALARM' : 'Normal', alarm ? kRed : kSky),
              const Spacer(),
              Text(_updated == null ? '' : 'updated ${_hhmm(_updated!)}',
                  style: const TextStyle(color: kMuted, fontSize: 12)),
            ]),
            const SizedBox(height: 12),
            if (_error != null)
              Glass(
                border: kRed,
                child: Row(children: [
                  const Icon(Icons.cloud_off, color: kRed),
                  const SizedBox(width: 10),
                  Expanded(child: Text(_error!, style: const TextStyle(color: kRed))),
                ]),
              ),

            // ---- hero readings
            Glass(
              padding: const EdgeInsets.all(20),
              border: alarm ? kRed : null,
              gradient: LinearGradient(
                begin: Alignment.topLeft,
                end: Alignment.bottomRight,
                colors: alarm
                    ? const [Color(0xFF7F1D1D), Color(0xFF450A0A)]
                    : const [Color(0xFF1E3A8A), Color(0xFF0C4A6E)],
              ),
              child: Column(
                crossAxisAlignment: CrossAxisAlignment.start,
                children: [
                  const Text('Room', style: TextStyle(color: Color(0xFFBFDBFE), fontWeight: FontWeight.w600)),
                  const SizedBox(height: 6),
                  Row(crossAxisAlignment: CrossAxisAlignment.end, children: [
                    Text(t == null ? '--.-' : t.toStringAsFixed(1),
                        style: const TextStyle(fontSize: 52, fontWeight: FontWeight.w800, height: 1)),
                    const Padding(
                        padding: EdgeInsets.only(bottom: 6, left: 4),
                        child: Text('°C', style: TextStyle(fontSize: 20, color: Color(0xFFBFDBFE)))),
                    const Spacer(),
                    Column(crossAxisAlignment: CrossAxisAlignment.end, children: [
                      Text(h == null ? '--' : '${h.toStringAsFixed(0)}%',
                          style: const TextStyle(fontSize: 30, fontWeight: FontWeight.w700, color: kCyan)),
                      const Text('humidity', style: TextStyle(color: Color(0xFFBFDBFE), fontSize: 12)),
                    ]),
                  ]),
                  const SizedBox(height: 12),
                  Text('Status: $status',
                      style: TextStyle(fontWeight: FontWeight.w700, color: alarm ? const Color(0xFFFCA5A5) : Colors.white)),
                ],
              ),
            ),

            // ---- trend chart
            Glass(
              child: Column(crossAxisAlignment: CrossAxisAlignment.start, children: [
                Row(children: [
                  const SectionTitle('Temperature trend'),
                  const Spacer(),
                  Text('limit ${tl.toStringAsFixed(1)}°C', style: const TextStyle(color: Color(0xFFF87171), fontSize: 12)),
                ]),
                SizedBox(
                  height: 150,
                  width: double.infinity,
                  child: _tHist.length < 2
                      ? const Center(child: Text('Collecting readings…', style: TextStyle(color: kMuted)))
                      : CustomPaint(painter: TrendPainter(List.of(_tHist), tl)),
                ),
                const SizedBox(height: 6),
                Text('last ${_tHist.length} readings · every ${kPollEvery.inSeconds} s',
                    style: const TextStyle(color: kMuted, fontSize: 12)),
              ]),
            ),

            // ---- controls
            Glass(
              padding: const EdgeInsets.fromLTRB(16, 16, 8, 8),
              child: Column(crossAxisAlignment: CrossAxisAlignment.start, children: [
                const SectionTitle('Controls'),
                _switchTile('Light', Icons.lightbulb_outline, 'Red LED on D3'),
                _switchTile('Fan', Icons.air, 'Green LED / relay on D0'),
                _switchTile('Alarm', Icons.notifications_active_outlined, 'Buzzer on D7 when a limit is crossed'),
              ]),
            ),

            // ---- limits
            Glass(
              child: Column(crossAxisAlignment: CrossAxisAlignment.start, children: [
                const SectionTitle('Alert limits'),
                Text('Temperature limit: ${tl.toStringAsFixed(1)} °C', style: const TextStyle(fontWeight: FontWeight.w600)),
                Slider(
                  value: tl.clamp(20, 60).toDouble(),
                  min: 20,
                  max: 60,
                  divisions: 80,
                  label: '${tl.toStringAsFixed(1)} °C',
                  onChanged: _online == false ? null : (v) => setState(() => _dragTl = v),
                  onChangeEnd: (v) async {
                    await _set('Room', 'Temp Limit', double.parse(v.toStringAsFixed(1)));
                    if (mounted) setState(() => _dragTl = null);
                  },
                ),
                Text('Humidity limit: ${hl.toStringAsFixed(0)} %', style: const TextStyle(fontWeight: FontWeight.w600)),
                Slider(
                  value: hl.clamp(30, 95).toDouble(),
                  min: 30,
                  max: 95,
                  divisions: 65,
                  label: '${hl.toStringAsFixed(0)} %',
                  onChanged: _online == false ? null : (v) => setState(() => _dragHl = v),
                  onChangeEnd: (v) async {
                    await _set('Room', 'Humidity Limit', v.roundToDouble());
                    if (mounted) setState(() => _dragHl = null);
                  },
                ),
              ]),
            ),

            // ---- alerts history
            Glass(
              child: Column(crossAxisAlignment: CrossAxisAlignment.start, children: [
                const SectionTitle('Alerts this session'),
                if (_alerts.isEmpty)
                  const Text('No alerts yet', style: TextStyle(color: kMuted))
                else
                  for (final a in _alerts.take(10))
                    Padding(
                      padding: const EdgeInsets.symmetric(vertical: 4),
                      child: Row(crossAxisAlignment: CrossAxisAlignment.start, children: [
                        Icon(a.contains('normal') ? Icons.check_circle_outline : Icons.warning_amber_rounded,
                            size: 18, color: a.contains('normal') ? kGreen : kRed),
                        const SizedBox(width: 8),
                        Expanded(child: Text(a)),
                      ]),
                    ),
              ]),
            ),

            // ---- about
            Glass(
              child: Column(crossAxisAlignment: CrossAxisAlignment.start, children: [
                const SectionTitle('Connection'),
                _info('Node ID', _id),
                _info('Firmware', _fw),
                _info('Device → cloud', 'MQTT over TLS (ESP RainMaker)'),
                _info('Cloud → app', 'HTTPS REST, polled every ${kPollEvery.inSeconds} s'),
              ]),
            ),
          ],
        ),
      ),
    );
  }

  Widget _switchTile(String device, IconData icon, String subtitle) {
    final on = _bool(device, 'Power');
    return SwitchListTile(
      contentPadding: const EdgeInsets.only(right: 8),
      secondary: Icon(icon, color: on ? kCyan : kMuted),
      title: Text(device, style: const TextStyle(fontWeight: FontWeight.w600)),
      subtitle: Text(subtitle, style: const TextStyle(color: kMuted, fontSize: 12)),
      value: on,
      onChanged: _online == false ? null : (v) => _set(device, 'Power', v),
    );
  }

  Widget _info(String k, String v) => Padding(
        padding: const EdgeInsets.symmetric(vertical: 4),
        child: Row(crossAxisAlignment: CrossAxisAlignment.start, children: [
          SizedBox(width: 120, child: Text(k, style: const TextStyle(color: kMuted))),
          Expanded(child: Text(v, style: const TextStyle(fontWeight: FontWeight.w500))),
        ]),
      );
}

// =====================================================================================
//  Temperature trend chart (no extra packages)
// =====================================================================================
class TrendPainter extends CustomPainter {
  final List<double> t;
  final double limit;
  TrendPainter(this.t, this.limit);

  @override
  void paint(Canvas c, Size s) {
    final grid = Paint()
      ..color = const Color(0x22FFFFFF)
      ..strokeWidth = 1;
    for (var i = 0; i <= 4; i++) {
      final y = s.height * i / 4;
      c.drawLine(Offset(0, y), Offset(s.width, y), grid);
    }
    double lo = math.min(t.reduce(math.min), limit) - 1;
    double hi = math.max(t.reduce(math.max), limit) + 1;
    double y(double v) => s.height - (v - lo) / (hi - lo) * s.height;
    double x(int i) => s.width * i / (t.length - 1);

    final line = Path();
    for (var i = 0; i < t.length; i++) {
      if (i == 0) {
        line.moveTo(x(i), y(t[i]));
      } else {
        line.lineTo(x(i), y(t[i]));
      }
    }
    final area = Path.from(line)
      ..lineTo(s.width, s.height)
      ..lineTo(0, s.height)
      ..close();
    c.drawPath(
        area,
        Paint()
          ..shader = const LinearGradient(
            begin: Alignment.topCenter,
            end: Alignment.bottomCenter,
            colors: [Color(0x663B82F6), Color(0x003B82F6)],
          ).createShader(Offset.zero & s));
    c.drawPath(
        line,
        Paint()
          ..color = kSky
          ..strokeWidth = 3
          ..style = PaintingStyle.stroke
          ..strokeJoin = StrokeJoin.round
          ..strokeCap = StrokeCap.round);

    // dashed limit line
    final ly = y(limit);
    final dash = Paint()
      ..color = const Color(0xFFF87171)
      ..strokeWidth = 2;
    for (double dx = 0; dx < s.width; dx += 12) {
      c.drawLine(Offset(dx, ly), Offset(math.min(dx + 6, s.width), ly), dash);
    }

    // latest point
    final last = Offset(s.width, y(t.last));
    c.drawCircle(last, 6, Paint()..color = t.last >= limit ? kRed : kSky);
    c.drawCircle(
        last,
        6,
        Paint()
          ..color = Colors.white
          ..style = PaintingStyle.stroke
          ..strokeWidth = 2);
  }

  @override
  bool shouldRepaint(covariant TrendPainter old) => true;
}
