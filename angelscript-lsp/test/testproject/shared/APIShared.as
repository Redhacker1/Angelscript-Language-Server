
external shared void ccbSetSceneNodeProperty(ISceneNode@ node, const string &in propName, const vector3df &in value);
external shared void ccbSetSceneNodeProperty(ISceneNode@ node, const string &in propName, const vector3di &in value);
external shared bool TraceWorld(const line3df &in, vector3df &out value);
//external shared Animator@ getScriptAnimator(IAnimator@ anim);
external shared abstract class Animator; // Script-side proxy base class that scripts can inherit from
external shared class AnimatorRotation;
external shared class AnimatorFlyCircle;
external shared class AnimatorFlyStraight;
external shared class AnimatorCollisionResponse;
external shared class AnimatorRigidPhysicsBody;
external shared class AnimatorSourceMovement;
external shared class AnimatorFPSMouseLook;

external shared class ScriptedModel;
external shared class ScriptedMesh;
external shared interface IRenderableInterface;
external shared abstract class SceneNode;

namespace CopperCube::Nodes
{
    external shared class ScriptedMeshSceneNode;
}

namespace irrlicht::Nodes 
{
    external shared class CameraSceneNode;
    external shared class CameraFPSSceneNode;
}

namespace GeometryCreator
{
    external shared ScriptedMesh@ createSphereMesh(float radius, int polyCountX, int polyCountY);
    external shared ScriptedMesh@ createBoxMesh(float size = 1.0f);
    external shared ScriptedMesh@ createCylinderMesh(const float radius, const float length, const uint tesselation, const SColor&in color = SColor(0xffffffff), const bool closeTop = true, const float oblique = 0.0f, const bool closeBottom = true);
}

float PI = 3.14159;
float RADTODEG = 360 / (PI * 2);
float DEGTORAD = PI / 180.0;

// Just a random flag...
const string IRR_SCENE_MANAGER_LAST_BULLET_IMPACT_POSITION = "BulletPositionImpact";