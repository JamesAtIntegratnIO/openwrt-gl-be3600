'use strict';
'require view';
'require rpc';
'require ui';
'require poll';

/* System > Firmware slots: the two firmware slots of the GL-BE3600
 * (/usr/sbin/fwslot, travel/SLOTS.md), through the "travel" ubus object. */

var callStatus = rpc.declare({ object: 'travel', method: 'slot_status', expect: { '': {} } });
var callAction = rpc.declare({ object: 'travel', method: 'slot_action', params: [ 'action' ], expect: { '': {} } });

function slotName(s) { return s ? 'Slot ' + s.toUpperCase() : 'unknown'; }

function lastText(last) {
	if (!last) return 'No upgrade recorded yet.';
	var m = last.match(/^(\S+)\s+(\S+)\s*(.*)$/);
	if (!m) return last;
	var what = {
		'committed': 'Kept after a healthy boot',
		'failed': 'Went back to the previous firmware',
		'probe-ok': 'Boot script check passed'
	}[m[1]] || m[1];
	return what + ' (' + m[2].replace('T', ' ').replace('Z', ' UTC') + ')' + (m[3] ? ': ' + m[3] : '');
}

function stateText(st) {
	switch (st.state) {
	case 'trial': return 'On trial. It becomes the default once the health check passes; a restart before that goes back to the other slot.';
	case 'committed': return 'Default. This is what the router boots.';
	case 'single': return 'Only one slot is in use. The second one is created by the next firmware upgrade.';
	default: return st.state || '';
	}
}

function rows(st) {
	var r = [
		[ _('Running'), slotName(st.booted) + ', ' + (st.version || '?') ],
		[ _('State'), stateText(st) ]
	];
	if (st.other && st.other != 'none')
		r.push([ _('Other slot'), slotName(st.other) + ', ' + (st.other_version || 'version unknown') ]);
	else
		r.push([ _('Other slot'), 'empty' ]);
	if (st.pending == '1')
		r.push([ _('Next restart'), 'Boots the other slot once, on trial.' ]);
	r.push([ _('Last result'), lastText(st.last) ]);
	r.push([ _('Boot script'), st.probed ? 'Checked on this bootloader.' : 'Not checked yet: run "fwslot probe" and restart before upgrades can use the second slot.' ]);
	return r;
}

return view.extend({
	load: function() { return callStatus(); },

	act: function(action, title, text) {
		return new Promise(function(resolve) {
			ui.showModal(title, [
				E('p', {}, text),
				E('div', { 'class': 'right' }, [
					E('button', { 'class': 'btn', 'click': function() { ui.hideModal(); resolve(); } }, _('Cancel')), ' ',
					E('button', { 'class': 'btn cbi-button-action important', 'click': function() {
						ui.hideModal();
						callAction(action).then(function(r) {
							if (r.ok) ui.addNotification(null, E('p', {}, action == 'try' ? 'Restarting into the other slot. Reload this page in about two minutes.' : 'Done.'), 'info');
							else ui.addNotification(null, E('p', {}, r.error || 'Failed.'), 'error');
							resolve();
						}).catch(function(e) { ui.addNotification(null, E('p', {}, e.message), 'error'); resolve(); });
					} }, title)
				])
			]);
		});
	},

	renderTable: function(st) {
		return E('table', { 'class': 'table' }, rows(st).map(function(r) {
			return E('tr', { 'class': 'tr' }, [
				E('td', { 'class': 'td left', 'width': '25%' }, r[0]),
				E('td', { 'class': 'td left' }, r[1])
			]);
		}));
	},

	renderButtons: function(st) {
		var self = this, b = [];
		if (st.state == 'committed' && st.probed && st.pending != '1')
			b.push(E('button', { 'class': 'btn cbi-button-action', 'click': function() {
				return self.act('try', 'Try the other slot', 'The router restarts into ' + slotName(st.other) + ' (' + (st.other_version || 'version unknown') + ') once. If it comes up healthy it becomes the default. If not, the next restart is back on ' + slotName(st.booted) + '.');
			} }, 'Try the other slot'));
		if (st.state == 'trial')
			b.push(E('button', { 'class': 'btn cbi-button-action', 'click': function() {
				return self.act('commit', 'Keep this firmware', 'Makes ' + slotName(st.booted) + ' the default now, without waiting for the health check.');
			} }, 'Keep this firmware'));
		if (st.pending == '1')
			b.push(E('button', { 'class': 'btn', 'click': function() {
				return self.act('cancel', 'Cancel the trial', 'The next restart boots ' + slotName(st.booted) + ' as usual.');
			} }, 'Cancel the trial'));
		return E('div', { 'class': 'cbi-page-actions', 'style': 'text-align:left' }, b);
	},

	render: function(st) {
		var self = this;
		var body = E('div', { 'id': 'fwslots' }, [ this.renderTable(st), this.renderButtons(st) ]);

		poll.add(function() {
			return callStatus().then(function(s) {
				var n = E('div', { 'id': 'fwslots' }, [ self.renderTable(s), self.renderButtons(s) ]);
				var old = document.getElementById('fwslots');
				if (old) old.parentNode.replaceChild(n, old);
			});
		}, 10);

		if (!st.supported)
			return E('div', {}, [ E('h2', {}, _('Firmware slots')), E('p', {}, 'This firmware has no slot support.') ]);

		return E('div', {}, [
			E('h2', {}, _('Firmware slots')),
			E('div', { 'class': 'cbi-map-descr' }, 'The router keeps two firmware installs. An upgrade is written to the slot that is not running and booted once on trial; if it does not come up healthy the router goes back to the other slot by itself.'),
			body
		]);
	},

	handleSave: null,
	handleSaveApply: null,
	handleReset: null
});
