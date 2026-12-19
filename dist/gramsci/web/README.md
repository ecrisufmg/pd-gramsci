# gramsci web controller

A page that shows the controls of a patch and keeps them in step with it, on the same computer, a tablet or a
phone. No dependencies, no build step, no internet connection.

| File | |
|---|---|
| `index.html` | the ready-made controller: builds itself from the patch |
| `gr-ui.js` | the controls and the connection, usable in your own pages |
| `gr-ui.css` | their styles |

## Use

In the patch, connect `gr.net.server` and `gr.osc.control` to each other in both directions:

```
[gr.net.server 8080]
|
[gr.osc.control]
|
(back to the inlet of the same [gr.net.server])
```

Open the address that `gr.net.server` reports. To reach it from other devices use `@lan 1`; the address then carries
a `?token=`, which the page passes on to the server.

- One panel per patch prefix, with the controls placed as in the patch. Narrow screens get a stacked layout;
  the *layout* button switches between `auto`, `patch` and `stacked` (also `?layout=stacked` in the address).
- **sync** reads all values again; **rescan** rebuilds the page after objects were added or removed.
- Drag as in the patch. Shift gives fine adjustment (on a number box: the digit under the pointer). Double click
  or double tap resets sliders, knobs, gain faders and multislider bars. Several faders can be moved at once on a
  touch screen.
- Controls: `slider`, `rslider`, `knob`, `numbox`, `switch`, `button`, `radio`, `tab`, `ddmenu`, `multislider`,
  `gain~`. Other objects appear as a dashed placeholder. Level meters and most icons are not drawn.

## Your own page

Copy the three files to a folder, edit, and point `gr.net.server` to it with `@root`.

```html
<link rel="stylesheet" href="gr-ui.css">
<div id="cutoff" style="width: 48px; height: 256px"></div>
<script src="gr-ui.js"></script>
<script>
  const link = GrUI.connect();
  const cutoff = GrUI.create('slider', {
    width: 24, height: 128, label: 'Cutoff',
    props: { min: 20, max: 20000, mode: 'log' },
    onChange: (values, info) => link.send('/gr/concert/cutoff', values, info)
  });
  document.getElementById('cutoff').appendChild(cutoff.el);
  link.onMessage((address, values) => { if (address === '/gr/concert/cutoff') cutoff.set(values); });
  link.onStatus((s) => { if (s === 'open') link.request('/gr/sync'); });
</script>
```

The API is described at the top of `gr-ui.js`.
