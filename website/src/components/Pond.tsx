import useBaseUrl from '@docusaurus/useBaseUrl';
import styles from './Pond.module.css';

// A repeating shoreline keeps the pixels square on very wide and narrow screens.
function Shore() {
  return (
    <svg viewBox="0 0 360 44" shapeRendering="crispEdges" aria-hidden="true">
      <path
        fill="var(--hill)"
        d="M0 12h10V9h6V7h11v2h8v3h6v2h8v2h15v3h8v-2h11v-2h6v-2h8v-2h16v3h6v2h8v2h12v2h26v-3h9v-2h11v-2h6v-3h18v2h7v3h8v3h29v-3h9v-2h8v-3h6V8h14v2h7v2h8v4h14v2h11v-2h9v-2h8v-2h13v13H0z"
      />
      <path
        fill="var(--trees)"
        d="M0 15h7v-2h5v2h9v2h5v-1h5v2h8v2h12v2h19v1h21v-2h14v-2h6v1h7v-3h5v1h4v2h11v2h14v-2h9v2h27v-3h6v-2h8v2h6v1h5v2h22v-1h10v-2h8v-2h6v-1h7v2h8v2h14v2h24v-1h11v-3h7v1h6v-3h9v-1h15v11H0z"
      />
      <path fill="var(--water)" d="M0 24h360v20H0z" />
      <path
        fill="var(--shine)"
        d="M0 24h360v1H0zm18 4h22v1H18zm10 3h6v1h-6zm14-3h5v1h-5zm13 7h12v1H55zm20-8h22v1H75zm37 5h17v1h-17zm5 3h6v1h-6zm18-8h12v1h-12zm19 4h6v1h-6zm17-2h19v1h-19zm27 6h13v1h-13zm-6 0h3v1h-3zm43-8h23v1h-23zm23 5h10v1h-10zm3 2h3v1h-3zm17-3h15v1h-15zm22-3h10v1h-10zm21 6h19v1h-19zm24-7h4v1h-4z"
      />
      <path
        fill="var(--ripple)"
        d="M0 26h15v1H0zm48 6h6v1h-6zm14 7h12v1H62zm42-11h13v1h-13zm-9 12h15v1H95zm36-2h14v1h-14zm20-11h14v1h-14zm9 10h12v1h-12zm35-10h18v1h-18zm24 3h8v1h-8zm12 8h20v1h-20zm42-1h11v1h-11zm28 2h7v1h-7zm9-5h6v1h-6zm32-8h18v1h-18z"
      />
    </svg>
  );
}

function Reeds() {
  return (
    <svg viewBox="0 0 70 36" shapeRendering="crispEdges" aria-hidden="true">
      <path
        fill="var(--reed)"
        d="M0 15h3v3h2v-5h2v-3h2v9h3v-6h2V5h1v17h2v-5h2v-4h2v11h3V10h1v13h1v-4h2v-3h2v8h2v2h3v-4h2v-3h2v5h2v3h2v1h6v3h-9v2H0z"
      />
      <path fill="var(--tip)" d="M13 1h3v8h-3zm10 4h3v7h-3z" />
      <path
        fill="var(--grass)"
        d="M0 20h3v3h3v4h2v-5h2v2h2v3h2v-5h2v-3h2v8h3v-2h2v4h3v-5h2v-2h2v7h4v-3h2v2h3v2h7v1h6v2H0z"
      />
      <path fill="var(--lily)" d="M0 32h34v1h9v1h-8v2H0zm47 0h9v1h-9zm10-5h9v2H55v-1h2z" />
      <path fill="#ffcc58" d="M57 25h2v-2h2v2h2v2h-6zM9 29h2v2H9zm24 1h2v2h-2z" />
    </svg>
  );
}

export default function Pond() {
  const duck = useBaseUrl('/img/duck.svg');
  return (
    <div className={styles.scene} aria-hidden="true">
      <div className={styles.clouds} />
      <div className={styles.horizon}>
        <Shore />
        <Shore />
        <Shore />
      </div>
      <div className={styles.reeds}>
        <Reeds />
      </div>
      <div className={styles.farBank}>
        <Reeds />
      </div>
      <div className={styles.duck}>
        <img src={duck} alt="" width="90" height="75" />
        <svg viewBox="0 0 48 6" shapeRendering="crispEdges">
          <path fill="var(--ripple)" d="M3 0h35v1H3zm9 2h20v1H12zm4 3h11v1H16z" />
          <path fill="var(--shine)" d="M0 1h12v1H0zm34 2h8v1h-8zm10 0h4v1h-4z" />
        </svg>
      </div>
    </div>
  );
}
