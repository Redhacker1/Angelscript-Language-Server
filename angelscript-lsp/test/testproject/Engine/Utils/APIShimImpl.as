
shared class vector4df
{
	float X;
	float Y;
	float Z;
	float W;

	vector4df() {}
	vector4df(float x, float y, float z, float w)
	{
		X = x;
		Y = y;
		Z = z;
		W = w;
	}
}

shared void ccbSetSceneNodeProperty(ISceneNode@ node, const string &in propName, const vector3df &in value)
{
	ccbSetSceneNodeProperty(node, propName, value.X, value.Y, value.Z);
}

shared void ccbSetSceneNodeProperty(ISceneNode@ node, const string &in propName, const vector3di &in value)
{
	ccbSetSceneNodeProperty(node, propName, value.X, value.Y, value.Z);
}

shared void ccbSetSceneNodePositionWithoutCollision(ISceneNode@ node, const vector3df &in position)
{
	ccbSetSceneNodePositionWithoutCollision(node, position.X, position.Y, position.Z);
}

shared bool ccbDoesLineCollideWithBoundingBoxOfSceneNode(ISceneNode@ node, const vector3df &in start, const vector3df &in end)
{
	return ccbDoesLineCollideWithBoundingBoxOfSceneNode(node, start.X, start.Y, start.Z, end.X, end.Y, end.Z);
}

shared bool ccbDoesLineCollideWithBoundingBoxOfSceneNode(ISceneNode@ node, const line3df &in line)
{
	return ccbDoesLineCollideWithBoundingBoxOfSceneNode(node, line.start, line.end);
}

shared vector3df ccbGetCollisionPointOfWorldWithLine(ISceneNode@ node, const vector3df &in start, const vector3df &in end)
{
	return ccbGetCollisionPointOfWorldWithLine(node, start.X, start.Y, start.Z, end.X, end.Y, end.Z);
}

shared vector3df ccbGetCollisionPointOfWorldWithLine(ISceneNode@ node, const line3df &in line)
{
	return ccbGetCollisionPointOfWorldWithLine(node, line.start, line.end);
}

shared void ccbSetPhysicsVelocity(ISceneNode@ node, const vector3df &in velocity)
{
	ccbSetPhysicsVelocity(node, velocity.X, velocity.Y, velocity.Z);
}

shared void ccbDrawColoredRectangle(const SColor &in clr, const recti &in rect)
{
	ccbDrawColoredRectangle(clr.color, rect.UpperLeftCorner.X, rect.UpperLeftCorner.Y, rect.LowerRightCorner.X, rect.LowerRightCorner.Y);
}

shared void ccbDrawTextureRectangle(const string &in texture, const recti &in rect)
{
	ccbDrawTextureRectangle(texture, rect.UpperLeftCorner.X, rect.UpperLeftCorner.Y, rect.LowerRightCorner.X, rect.LowerRightCorner.Y);
}

shared void ccbDrawTextureRectangleWithAlpha(const string &in texture, const recti &in rect)
{
	ccbDrawTextureRectangleWithAlpha(texture, rect.UpperLeftCorner.X, rect.UpperLeftCorner.Y, rect.LowerRightCorner.X, rect.LowerRightCorner.Y);
}

shared void ccbRenderToTexture(ISceneNode@ node, ISceneNode@ cam, int matIdx, const vector2di &in resolution)
{
	ccbRenderToTexture(node, cam, matIdx, resolution.X, resolution.Y);
}

shared void ccbSplitScreen(ISceneNode@ cam1, const recti &in view1, ISceneNode@ cam2, const recti &in view2)
{
	ccbSplitScreen(cam1, view1.UpperLeftCorner.X, view1.UpperLeftCorner.Y, view1.LowerRightCorner.X, view1.LowerRightCorner.Y,
	                cam2, view2.UpperLeftCorner.X, view2.UpperLeftCorner.Y, view2.LowerRightCorner.X, view2.LowerRightCorner.Y);
}

shared void ccbSetShaderConstant(int stage, string name, const vector4df &in value)
{
	ccbSetShaderConstant(stage, name, value.X, value.Y, value.Z, value.W);
};


shared bool TraceWorld(const line3df &in line, vector3df &out value)
{
	return TraceWorld(line.start, line.end, value);
}


const string ALLOW_ZWRITE_ON_TRANSPARENT = "Allow_ZWrite_On_Transparent";

const string CSM_TEXTURE_PATH = "CSM_TexturePath";

const string LMTS_TEXTURE_PATH = "LMTS_TexturePath";

const string MY3D_TEXTURE_PATH = "MY3D_TexturePath";

const string COLLADA_CREATE_SCENE_INSTANCES = "COLLADA_CreateSceneInstances";

const string DMF_TEXTURE_PATH = "DMF_TexturePath";
const string DMF_USE_MATERIALS_DIRS = "DMF_MaterialsDir";
const string DMF_ALPHA_CHANNEL_REF = "DMF_AlphaRef";

const string DMF_FLIP_ALPHA_TEXTURES = "DMF_FlipAlpha";
const string OBJ_LOADER_IGNORE_GROUPS = "OBJ_IgnoreGroups";
const string IRR_SCENE_MANAGER_IS_EDITOR = "IRR_Editor";
const string IRR_SCENE_MANAGER_EDITOR_DEFAULT_TEXTURES_DIR = "IRR_Editor_Defaulttextures";
const string IRR_SCENE_MANAGER_IS_RELOADED_INSTANCE = "IRR_Reloaded";
const string IRR_SCENE_MANAGER_LAST_BULLET_IMPACT_POSITION = "BulletPositionImpact";


float PI = 3.14159;
float RADTODEG = 360 / (PI * 2);
float DEGTORAD = PI / 180.0;