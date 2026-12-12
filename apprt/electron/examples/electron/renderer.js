// A phone-sized slab in a lit room, the emulated screen on its face; drag on the screen = touch,
// drag elsewhere = orbit. Keys: H home, P power, +/- volume.
import * as THREE from 'three';
import { OrbitControls } from 'three/addons/controls/OrbitControls.js';
import { PurplishClient } from 'purplish/client.js';
import { PurplishScreen } from 'purplish/three.js';

const status = document.getElementById('status');
const url = await window.purplish.url();
const client = new PurplishClient(url);
const screen = new PurplishScreen(client);

const renderer = new THREE.WebGLRenderer({ antialias: true });
renderer.setPixelRatio(devicePixelRatio);
renderer.setSize(innerWidth, innerHeight);
document.body.appendChild(renderer.domElement);
const scene = new THREE.Scene();
scene.background = new THREE.Color(0x202024);
const camera = new THREE.PerspectiveCamera(35, innerWidth / innerHeight, 0.01, 10);
camera.position.set(0, 0, 0.32);
scene.add(new THREE.HemisphereLight(0xffffff, 0x404040, 2));

const hello = await client.ready;
const w = 0.0494, h = (w * hello.height) / hello.width; // iPhone 4 screen is ~49 mm wide
const phone = new THREE.Group();
const body = new THREE.Mesh(new THREE.BoxGeometry(w * 1.17, h * 1.55, 0.0093), new THREE.MeshStandardMaterial({ color: 0x0b0b0c, roughness: 0.35 }));
const glass = screen.createMesh(w);
glass.position.z = 0.0047;
phone.add(body, glass);
scene.add(phone);

const controls = new OrbitControls(camera, renderer.domElement);
screen.attachPointer({ domElement: renderer.domElement, camera, mesh: glass });
screen.attachKeys(window);

client.on('frame', () => (status.textContent = `${client.profile}  ${client.width}x${client.height}  frame ${client.seq}`));
client.on('disconnect', () => (status.textContent = 'reconnecting…'));
client.on('exit', (e) => (status.textContent = `iOS exited: ${e.reason}`));

addEventListener('resize', () => {
  camera.aspect = innerWidth / innerHeight;
  camera.updateProjectionMatrix();
  renderer.setSize(innerWidth, innerHeight);
});
renderer.setAnimationLoop(() => { controls.update(); renderer.render(scene, camera); });
